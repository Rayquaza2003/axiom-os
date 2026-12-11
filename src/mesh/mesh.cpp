// P4 mesh: encrypted two-device replication of the object store and graph.
//
// Objects are content-addressed, so replication is a set union and cannot conflict. Edges merge
// last-writer-wins per (src, type, dst); deletions travel as tombstones. Devices pair by sharing one 32-byte
// key, used as the PSK of a Noise NNpsk0 handshake (mutual auth, forward secrecy, no replay).
//
// Addresses: `host:port` dials directly; `relay://host:port` meets the peer at a relay (both sides dial out, so
// NAT is no obstacle; the relay only pipes Noise ciphertext). A comma-separated list fails over in order, e.g.
// `192.168.1.5:7777,relay://relay.example:7778`.
//
// Resource broker: a serving device also runs `Embed` / `Generate` / `Speak` jobs for its peers at BACKGROUND
// priority (its own user always wins), so a laptop can borrow a desktop's model or speakers.
//
// Wire: each Noise message is one length-prefixed frame; a JSON message (`{"t": "Hello", ...}`) is split into
// Noise messages whose plaintext starts with a "more follows" byte. Unchanged from the Rust build, so a C++
// device syncs with a Rust one.
//
// ponytail: full id/edge exchange (O(n) per sync) instead of vector-clock deltas; no UDP hole punching (the
// relay covers NAT); more than two devices converge by pairwise syncs. Replace when more than a handful of
// devices or ~1M objects are in play.
#include "mesh.hpp"

#include <blake3.h>
#include <sodium.h>

#include <cstring>
#include <map>
#include <set>
#include <thread>

namespace ax::mesh {

using platform::Conn;

constexpr size_t MAX_FRAME = 64 << 20;
constexpr size_t BATCH = 2000;
constexpr size_t NOISE_MAX = 65535;
/// Plaintext per Noise message: max length minus the AEAD tag and our one-byte "more follows" flag.
constexpr size_t PIECE = NOISE_MAX - 16 - 1;
constexpr uint8_t ROLE_SERVE = 0, ROLE_DIAL = 1;
constexpr size_t MAX_ROOMS = 1024;

std::string Stats::debug() const {
    return std::format("Stats {{ objects_in: {}, objects_out: {}, edges_in: {}, jobs: {} }}", objects_in, objects_out, edges_in, jobs);
}

// --- BLAKE2s and Noise_NNpsk0_25519_ChaChaPoly_BLAKE2s -------------------------------------------------

using H32 = std::array<uint8_t, 32>;

namespace {
struct Blake2s {
    static constexpr uint32_t IV[8] = {0x6A09E667, 0xBB67AE85, 0x3C6EF372, 0xA54FF53A, 0x510E527F, 0x9B05688C, 0x1F83D9AB, 0x5BE0CD19};
    static constexpr uint8_t SIGMA[10][16] = {
        {0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15}, {14, 10, 4, 8, 9, 15, 13, 6, 1, 12, 0, 2, 11, 7, 5, 3},
        {11, 8, 12, 0, 5, 2, 15, 13, 10, 14, 3, 6, 7, 1, 9, 4}, {7, 9, 3, 1, 13, 12, 11, 14, 2, 6, 5, 10, 4, 0, 15, 8},
        {9, 0, 5, 7, 2, 4, 10, 15, 14, 1, 11, 12, 6, 8, 3, 13}, {2, 12, 6, 10, 0, 11, 8, 3, 4, 13, 7, 5, 15, 14, 1, 9},
        {12, 5, 1, 15, 14, 13, 4, 10, 0, 7, 6, 3, 9, 2, 8, 11}, {13, 11, 7, 14, 12, 1, 3, 9, 5, 0, 15, 4, 8, 6, 2, 10},
        {6, 15, 14, 9, 11, 3, 0, 8, 12, 2, 13, 7, 1, 4, 10, 5}, {10, 2, 8, 4, 7, 6, 1, 5, 15, 11, 9, 14, 3, 12, 13, 0}};
    uint32_t h[8];
    uint64_t t = 0;
    uint8_t buf[64];
    size_t len = 0;

    Blake2s() {
        std::memcpy(h, IV, sizeof h);
        h[0] ^= 0x01010000 ^ 32;  // digest length 32, no key
    }
    static uint32_t rotr(uint32_t x, int n) { return x >> n | x << (32 - n); }
    void compress(bool last) {
        uint32_t m[16], v[16];
        for (int i = 0; i < 16; i++) m[i] = uint32_t(buf[4 * i]) | uint32_t(buf[4 * i + 1]) << 8 | uint32_t(buf[4 * i + 2]) << 16 | uint32_t(buf[4 * i + 3]) << 24;
        for (int i = 0; i < 8; i++) v[i] = h[i], v[i + 8] = IV[i];
        v[12] ^= static_cast<uint32_t>(t);
        v[13] ^= static_cast<uint32_t>(t >> 32);
        if (last) v[14] = ~v[14];
        auto g = [&](int a, int b, int c, int d, uint32_t x, uint32_t y) {
            v[a] += v[b] + x, v[d] = rotr(v[d] ^ v[a], 16), v[c] += v[d], v[b] = rotr(v[b] ^ v[c], 12);
            v[a] += v[b] + y, v[d] = rotr(v[d] ^ v[a], 8), v[c] += v[d], v[b] = rotr(v[b] ^ v[c], 7);
        };
        for (auto& s : SIGMA) {
            g(0, 4, 8, 12, m[s[0]], m[s[1]]), g(1, 5, 9, 13, m[s[2]], m[s[3]]);
            g(2, 6, 10, 14, m[s[4]], m[s[5]]), g(3, 7, 11, 15, m[s[6]], m[s[7]]);
            g(0, 5, 10, 15, m[s[8]], m[s[9]]), g(1, 6, 11, 12, m[s[10]], m[s[11]]);
            g(2, 7, 8, 13, m[s[12]], m[s[13]]), g(3, 4, 9, 14, m[s[14]], m[s[15]]);
        }
        for (int i = 0; i < 8; i++) h[i] ^= v[i] ^ v[i + 8];
    }
    Blake2s& update(std::string_view d) {
        while (!d.empty()) {
            if (len == 64) {  // the last block waits for `final`, which flags it
                t += 64;
                compress(false);
                len = 0;
            }
            size_t n = std::min(64 - len, d.size());
            std::memcpy(buf + len, d.data(), n);
            len += n;
            d.remove_prefix(n);
        }
        return *this;
    }
    H32 final() {
        t += len;
        std::memset(buf + len, 0, 64 - len);
        compress(true);
        H32 out;
        for (int i = 0; i < 32; i++) out[i] = static_cast<uint8_t>(h[i / 4] >> (8 * (i % 4)));
        return out;
    }
};

std::string_view sv(const H32& h) {
    return {reinterpret_cast<const char*>(h.data()), h.size()};
}

H32 hmac(const H32& key, std::string_view data) {
    uint8_t k[64] = {};
    std::memcpy(k, key.data(), 32);
    std::string ipad(64, '\0'), opad(64, '\0');
    for (int i = 0; i < 64; i++) ipad[i] = static_cast<char>(k[i] ^ 0x36), opad[i] = static_cast<char>(k[i] ^ 0x5c);
    auto inner = Blake2s().update(ipad).update(data).final();
    return Blake2s().update(opad).update(sv(inner)).final();
}

/// Noise's HKDF: three outputs (callers use two or three).
std::array<H32, 3> hkdf(const H32& ck, std::string_view ikm) {
    auto tk = hmac(ck, ikm);
    auto o1 = hmac(tk, "\x01");
    auto o2 = hmac(tk, std::string(sv(o1)) + "\x02");
    auto o3 = hmac(tk, std::string(sv(o2)) + "\x03");
    return {o1, o2, o3};
}

struct Cipher {
    H32 k{};
    uint64_t n = 0;
    std::string encrypt(std::string_view ad, std::string_view pt) {
        uint8_t nonce[12] = {};
        for (int i = 0; i < 8; i++) nonce[4 + i] = static_cast<uint8_t>(n >> (8 * i));
        n++;
        std::string ct(pt.size() + 16, '\0');
        unsigned long long len;
        crypto_aead_chacha20poly1305_ietf_encrypt(reinterpret_cast<uint8_t*>(ct.data()), &len, reinterpret_cast<const uint8_t*>(pt.data()),
                                                  pt.size(), reinterpret_cast<const uint8_t*>(ad.data()), ad.size(), nullptr, nonce, k.data());
        return ct;
    }
    std::optional<std::string> decrypt(std::string_view ad, std::string_view ct) {
        if (ct.size() < 16) return std::nullopt;
        uint8_t nonce[12] = {};
        for (int i = 0; i < 8; i++) nonce[4 + i] = static_cast<uint8_t>(n >> (8 * i));
        std::string pt(ct.size() - 16, '\0');
        unsigned long long len;
        if (crypto_aead_chacha20poly1305_ietf_decrypt(reinterpret_cast<uint8_t*>(pt.data()), &len, nullptr,
                                                      reinterpret_cast<const uint8_t*>(ct.data()), ct.size(),
                                                      reinterpret_cast<const uint8_t*>(ad.data()), ad.size(), nonce, k.data()) != 0)
            return std::nullopt;
        n++;
        return pt;
    }
};

/// The handshake's symmetric state (Noise spec, section 5.2).
struct Symmetric {
    H32 ck, h;
    Cipher c;
    bool has_k = false;
    Symmetric() {
        h = Blake2s().update("Noise_NNpsk0_25519_ChaChaPoly_BLAKE2s").final();  // longer than 32 bytes: hashed
        ck = h;
        mix_hash("");  // empty prologue
    }
    void mix_hash(std::string_view d) { h = Blake2s().update(sv(h)).update(d).final(); }
    void mix_key(std::string_view ikm) {
        auto o = hkdf(ck, ikm);
        ck = o[0], c = Cipher{o[1], 0}, has_k = true;
    }
    void mix_key_and_hash(std::string_view ikm) {
        auto o = hkdf(ck, ikm);
        ck = o[0];
        mix_hash(sv(o[1]));
        c = Cipher{o[2], 0}, has_k = true;
    }
    std::string encrypt_and_hash(std::string_view pt) {
        std::string ct = has_k ? c.encrypt(sv(h), pt) : std::string(pt);
        mix_hash(ct);
        return ct;
    }
    std::optional<std::string> decrypt_and_hash(std::string_view ct) {
        auto pt = has_k ? c.decrypt(sv(h), ct) : std::optional<std::string>(ct);
        if (pt) mix_hash(ct);
        return pt;
    }
    std::pair<Cipher, Cipher> split() {
        auto o = hkdf(ck, "");
        return {Cipher{o[0], 0}, Cipher{o[1], 0}};
    }
};

const int sodium_ready = sodium_init();
}  // namespace

std::array<uint8_t, 32> blake2s(std::string_view data) {
    return Blake2s().update(data).final();
}

// --- encrypted channel -------------------------------------------------------------------------------

namespace {
struct Chan {
    Conn conn;
    Cipher tx, rx;

    /// NNpsk0: -> psk, e  /  <- e, ee. A wrong key fails the first read on the responder.
    static Chan handshake(Conn conn, const Key& key, bool initiator) {
        (void)sodium_ready;
        std::string_view psk(reinterpret_cast<const char*>(key.data()), key.size());
        Symmetric s;
        H32 epub, epriv;
        crypto_box_keypair(epub.data(), epriv.data());
        auto mix_e = [&](std::string_view pub) {
            s.mix_hash(pub);
            s.mix_key(pub);  // psk handshakes also mix the ephemeral key into the cipher key
        };
        auto ee = [&](std::string_view re) {
            H32 shared;
            if (crypto_scalarmult(shared.data(), epriv.data(), reinterpret_cast<const uint8_t*>(re.data())) != 0)
                fail("authentication failed (wrong key?)");
            s.mix_key(sv(shared));
        };
        auto read_e = [&](const std::string& msg) -> std::string_view {
            if (msg.size() < 32) fail("authentication failed (wrong key?)");
            return std::string_view(msg).substr(0, 32);
        };
        if (initiator) {
            s.mix_key_and_hash(psk);
            mix_e(sv(epub));
            conn.send(std::string(sv(epub)) + s.encrypt_and_hash(""));
            auto msg = conn.recv(NOISE_MAX);
            auto re = read_e(msg);
            mix_e(re);
            ee(re);
            if (!s.decrypt_and_hash(std::string_view(msg).substr(32))) fail("authentication failed (wrong key?)");
            auto [c1, c2] = s.split();
            return Chan{std::move(conn), c1, c2};
        }
        auto msg = conn.recv(NOISE_MAX);
        s.mix_key_and_hash(psk);
        auto re = read_e(msg);
        mix_e(re);
        if (!s.decrypt_and_hash(std::string_view(msg).substr(32))) fail("authentication failed (wrong key?)");
        mix_e(sv(epub));
        std::string re_copy(re);
        ee(re_copy);
        conn.send(std::string(sv(epub)) + s.encrypt_and_hash(""));
        auto [c1, c2] = s.split();
        return Chan{std::move(conn), c2, c1};
    }

    void send(const json& m) {
        std::string pt = m.dump(-1, ' ', false, json::error_handler_t::replace);
        for (size_t at = 0; at < pt.size(); at += PIECE) {
            char more = at + PIECE < pt.size() ? 1 : 0;
            conn.send(tx.encrypt("", std::string(1, more) + pt.substr(at, PIECE)));
        }
    }

    json recv() {
        std::string pt;
        while (true) {
            auto ct = conn.recv(NOISE_MAX);
            auto p = rx.decrypt("", ct);
            if (!p) fail("authentication failed");
            if (p->empty()) fail("empty frame");
            pt += p->substr(1);
            if (pt.size() > MAX_FRAME) fail("message exceeds {} bytes", MAX_FRAME);
            if ((*p)[0] == 0) {
                auto v = try_parse_json(pt);
                if (!v || !jget(*v, "t").is_string()) fail("malformed message");
                return *v;
            }
        }
    }
};

json msg(const char* t, json fields = json::object()) {
    fields["t"] = t;
    return fields;
}

bool is(const json& m, const char* t) {
    return jget(m, "t") == t;
}

std::string b64(std::string_view d) {
    std::string out(sodium_base64_ENCODED_LEN(d.size(), sodium_base64_VARIANT_ORIGINAL), '\0');
    sodium_bin2base64(out.data(), out.size(), reinterpret_cast<const uint8_t*>(d.data()), d.size(), sodium_base64_VARIANT_ORIGINAL);
    out.resize(std::strlen(out.c_str()));
    return out;
}

std::string unb64(const std::string& s) {
    std::string out(s.size(), '\0');
    size_t len;
    if (sodium_base642bin(reinterpret_cast<uint8_t*>(out.data()), out.size(), s.data(), s.size(), nullptr, &len, nullptr,
                          sodium_base64_VARIANT_ORIGINAL) != 0)
        fail("bad base64");
    out.resize(len);
    return out;
}
}  // namespace

// --- pairing ---------------------------------------------------------------------------------------------

Path key_path(const Path& home) {
    return home / "mesh.key";
}

Key load_or_create_key(const Path& home) {
    auto p = key_path(home);
    if (!platform::exists(p)) platform::write_secret(p, platform::random_bytes(32));
    auto b = platform::read_file(p);
    if (b.size() != 32) fail("{} is not a 32-byte key", p.string());
    Key k;
    std::copy(b.begin(), b.end(), k.begin());
    return k;
}

std::string key_to_hex(const Key& k) {
    return hex(k.data(), k.size());
}

void join(const Path& home, const std::string& h) {
    auto t = trim(h);
    if (t.size() != 64) fail("key must be 64 hex characters");
    platform::write_secret(key_path(home), unhex(t, 32));
}

// --- addressing: direct, relay, failover ------------------------------------------------------------------

/// The relay sees only this, never the key.
static std::array<uint8_t, 32> room(const Key& key) {
    blake3_hasher h;
    blake3_hasher_init_derive_key(&h, "axiom mesh relay room v1");
    blake3_hasher_update(&h, key.data(), key.size());
    std::array<uint8_t, 32> out;
    blake3_hasher_finalize(&h, out.data(), out.size());
    return out;
}

static std::string hello(const Key& key, uint8_t role) {
    auto r = room(key);
    return std::string(reinterpret_cast<const char*>(r.data()), r.size()) + static_cast<char>(role);
}

static Conn dial_one(const std::string& addr, const Key& key) {
    if (!addr.starts_with("relay://")) return platform::dial(addr);
    auto relay = addr.substr(8);
    auto c = platform::dial(relay);
    c.send(hello(key, ROLE_DIAL));
    if (c.recv(1) != "P") fail("no peer waiting at relay {}", relay);
    return c;
}

/// Tries each comma-separated address in order; the first that connects wins.
static Chan connect(const std::string& addrs, const Key& key) {
    std::vector<std::string> errs;
    for (auto a : split(addrs, ",")) {
        auto addr = std::string(trim(a));
        if (addr.empty()) continue;
        std::optional<Conn> c;
        try {
            c.emplace(dial_one(addr, key));
        } catch (const std::exception& e) {
            errs.push_back(e.what());
            continue;
        }
        return Chan::handshake(std::move(*c), key, true);
    }
    fail("no address reachable: {}", errs.empty() ? std::string("none given") : ax::join(errs, "; "));
}

static void relay_one(Conn c, std::mutex& m, std::map<std::array<uint8_t, 32>, Conn>& parked) {
    auto h = c.recv(33);
    if (h.size() != 33) fail("bad relay hello");
    std::array<uint8_t, 32> r;
    std::memcpy(r.data(), h.data(), 32);
    if (static_cast<uint8_t>(h[32]) == ROLE_SERVE) {
        std::lock_guard l(m);
        if (parked.size() >= MAX_ROOMS && !parked.contains(r)) fail("relay full");
        parked.insert_or_assign(r, std::move(c));  // a newer serve replaces a stale one
        return;
    }
    std::optional<Conn> peer;
    {
        std::lock_guard l(m);
        if (auto it = parked.find(r); it != parked.end()) {
            peer.emplace(std::move(it->second));
            parked.erase(it);
        }
    }
    if (!peer) return c.send("N");
    peer->send("P");
    c.send("P");
    platform::splice(std::move(c), std::move(*peer));
}

void relay(const platform::Listener& l) {
    auto state = std::make_shared<std::pair<std::mutex, std::map<std::array<uint8_t, 32>, Conn>>>();
    while (true) {
        std::optional<Conn> c;
        try {
            c.emplace(l.accept());
        } catch (const std::exception&) {
            continue;
        }
        std::thread([c = std::make_shared<Conn>(std::move(*c)), state] {
            try {
                relay_one(std::move(*c), state->first, state->second);
            } catch (const std::exception&) {
            }
        }).detach();
    }
}

// --- sync -------------------------------------------------------------------------------------------------

static void send_edges(Chan& c, Store& store) {
    auto rows = store.edge_rows();
    for (size_t i = 0; i < rows.size(); i += BATCH) {
        json r = json::array();
        for (size_t k = i; k < std::min(rows.size(), i + BATCH); k++) {
            auto& e = rows[k];
            r.push_back({e.src, e.ty, e.dst, e.conf, e.source, e.ts});
        }
        c.send(msg("Edges", {{"rows", r}}));
    }
    auto tombs = store.tombstone_rows();
    for (size_t i = 0; i < tombs.size(); i += BATCH) {
        json r = json::array();
        for (size_t k = i; k < std::min(tombs.size(), i + BATCH); k++) r.push_back({tombs[k].src, tombs[k].ty, tombs[k].dst, tombs[k].ts});
        c.send(msg("Tombs", {{"rows", r}}));
    }
}

static void send_ids_edges(Chan& c, Store& store) {
    auto ids = store.object_ids();
    for (size_t i = 0; i < ids.size(); i += BATCH)
        c.send(msg("Ids", {{"ids", std::vector<std::string>(ids.begin() + i, ids.begin() + std::min(ids.size(), i + BATCH))}}));
    send_edges(c, store);
}

static void send_objects(Chan& c, Store& store, const std::vector<std::string>& ids) {
    for (auto& id : ids) {
        auto b = store.export_object(id);
        json chunks = json::array(), passages = json::array();
        for (auto& [h, d] : b.chunks) chunks.push_back({h, b64(d)});
        for (auto& [t, e] : b.passages) passages.push_back({t, b64(e)});
        c.send(msg("Obj", {{"o", {{"id", b.id}, {"size", b.size}, {"created", b.created}, {"chunks", chunks}, {"passages", passages}}}}));
    }
}

static ObjectBundle from_wire(const json& o) {
    ObjectBundle b{o.at("id").get<std::string>(), o.at("size").get<int64_t>(), o.at("created").get<double>(), {}, {}};
    for (auto& c : o.at("chunks")) b.chunks.emplace_back(c.at(0).get<std::string>(), unb64(c.at(1).get<std::string>()));
    for (auto& p : o.at("passages")) b.passages.emplace_back(p.at(0).get<std::string>(), unb64(p.at(1).get<std::string>()));
    return b;
}

/// Read frames until `End`, applying objects and edges. Returns (peer ids, want list).
static std::pair<std::set<std::string>, std::vector<std::string>> receive(Chan& c, Store& store, Stats& stats) {
    std::set<std::string> ids;
    while (true) {
        auto m = c.recv();
        try {
            if (is(m, "Ids")) {
                for (auto& i : m.at("ids")) ids.insert(i.get<std::string>());
            } else if (is(m, "Edges")) {
                for (auto& r : m.at("rows")) {
                    store.merge_edge({r.at(0).get<std::string>(), r.at(1).get<std::string>(), r.at(2).get<std::string>(), r.at(3).get<double>(),
                                      r.at(4).get<std::string>(), r.at(5).get<double>()});
                    stats.edges_in++;
                }
            } else if (is(m, "Tombs")) {
                for (auto& r : m.at("rows")) {
                    store.merge_tombstone({r.at(0).get<std::string>(), r.at(1).get<std::string>(), r.at(2).get<std::string>(), r.at(3).get<double>()});
                    stats.edges_in++;
                }
            } else if (is(m, "Obj")) {
                store.import_object(from_wire(m.at("o")));
                stats.objects_in++;
            } else if (is(m, "End")) {
                return {ids, m.at("want").get<std::vector<std::string>>()};
            } else {
                fail("unexpected message");
            }
        } catch (const json::exception& e) {
            fail("malformed message: {}", e.what());
        }
    }
}

static void check_dim(Store& store, const json& m) {
    if (!is(m, "Hello")) fail("expected hello");
    auto dim = ju64(jget(m, "dim"));
    if (!dim) fail("expected hello");
    if (*dim != store.dim()) fail("peer uses {}-dim embeddings, this store uses {}", *dim, store.dim());
}

Stats sync(const std::string& addrs, Store& store, const Key& key) {
    auto c = connect(addrs, key);
    c.send(msg("Hello", {{"dim", store.dim()}}));
    send_ids_edges(c, store);
    c.send(msg("End", {{"want", json::array()}}));
    check_dim(store, c.recv());
    Stats stats;
    auto [_, want] = store.atomic([&] { return receive(c, store, stats); });
    send_objects(c, store, want);
    stats.objects_out = want.size();
    c.send(msg("End", {{"want", json::array()}}));
    if (!is(c.recv(), "Ack")) fail("peer did not acknowledge");
    return stats;
}

static Stats run_job(Chan& c, Nrm* nrm, const json& m);

static Stats serve_conn(Conn conn, Store& store, const Key& key, Nrm* nrm) {
    auto c = Chan::handshake(std::move(conn), key, false);
    auto first = c.recv();
    if (!is(first, "Hello")) return run_job(c, nrm, first);
    check_dim(store, first);
    Stats stats;
    auto [theirs, _] = store.atomic([&] { return receive(c, store, stats); });
    auto ids = store.object_ids();
    std::set<std::string> mine(ids.begin(), ids.end());
    std::vector<std::string> missing_there, want;
    std::set_difference(mine.begin(), mine.end(), theirs.begin(), theirs.end(), std::back_inserter(missing_there));
    std::set_difference(theirs.begin(), theirs.end(), mine.begin(), mine.end(), std::back_inserter(want));
    c.send(msg("Hello", {{"dim", store.dim()}}));
    send_edges(c, store);
    send_objects(c, store, missing_there);
    stats.objects_out = missing_there.size();
    c.send(msg("End", {{"want", want}}));
    Stats pushed;
    store.atomic([&] { receive(c, store, pushed); });
    stats.objects_in += pushed.objects_in;
    c.send(msg("Ack", {{"objects", pushed.objects_in}}));
    return stats;
}

Stats serve_one(const platform::Listener& l, Store& store, const Key& key, Nrm* nrm) {
    return serve_conn(l.accept(), store, key, nrm);
}

std::optional<Stats> serve_relay(const std::string& relay, Store& store, const Key& key, Nrm* nrm, std::chrono::milliseconds wait) {
    auto r = relay.starts_with("relay://") ? relay.substr(8) : relay;
    auto c = platform::dial(r);
    c.send(hello(key, ROLE_SERVE));
    auto b = c.recv_within(1, wait);
    if (!b) return std::nullopt;
    if (*b != "P") fail("unexpected relay reply");
    return serve_conn(std::move(c), store, key, nrm);
}

// --- resource broker --------------------------------------------------------------------------------------

static Stats run_job(Chan& c, Nrm* nrm, const json& m) {
    if (!nrm) {
        c.send(msg("Fail", {{"error", "this device does not run jobs for peers"}}));
        fail("peer asked for a job; jobs are disabled");
    }
    json reply;
    try {
        if (is(m, "Info")) {
            reply = msg("Caps", {{"dim", nrm->backend->dim()}, {"llm", nrm->backend->has_llm()}});
        } else if (is(m, "Embed")) {
            reply = msg("Vectors", {{"v", nrm->embed(BACKGROUND, m.at("texts").get<std::vector<std::string>>())}});
        } else if (is(m, "Generate")) {
            reply = msg("Text", {{"s", nrm->generate(BACKGROUND, m.at("prompt").get<std::string>())}});
        } else if (is(m, "Chat")) {
            reply = msg("Chat", {{"body", nrm->chat(BACKGROUND, m.at("body"))}});
        } else if (is(m, "Speak")) {
            platform::speak(m.at("text").get<std::string>());
            reply = msg("Text", {{"s", ""}});
        } else {
            fail("unexpected message");
        }
    } catch (const std::exception& e) {
        if (std::string(e.what()) == "unexpected message") throw;
        reply = msg("Fail", {{"error", e.what()}});
    }
    c.send(reply);
    return Stats{0, 0, 0, 1};
}

static json request(const std::string& addrs, const Key& key, const json& m) {
    auto c = connect(addrs, key);
    c.send(m);
    auto r = c.recv();
    if (is(r, "Fail")) fail("peer: {}", jstr_or(jget(r, "error"), ""));
    return r;
}

void remote_speak(const std::string& addrs, const Key& key, const std::string& text) {
    request(addrs, key, msg("Speak", {{"text", text}}));
}

std::shared_ptr<RemoteBackend> RemoteBackend::connect(const std::string& addrs, const Key& key, std::function<void(size_t)> audit) {
    auto r = request(addrs, key, msg("Info"));
    auto dim = ju64(jget(r, "dim"));
    if (!is(r, "Caps") || !dim) fail("peer did not report its capabilities");
    return std::make_shared<RemoteBackend>(addrs, key, *dim, jget(r, "llm") == true, std::move(audit));
}

Vecs RemoteBackend::embed(const std::vector<std::string>& texts) {
    size_t n = 0;
    for (auto& t : texts) n += t.size();
    audit(n);
    auto r = request(addrs, key, msg("Embed", {{"texts", texts}}));
    try {
        if (is(r, "Vectors")) {
            auto v = r.at("v").get<Vecs>();
            if (v.size() == texts.size() && std::all_of(v.begin(), v.end(), [&](const Vec& x) { return x.size() == dim_; })) return v;
        }
    } catch (const json::exception&) {
    }
    fail("peer sent a malformed embedding reply");
}

std::string RemoteBackend::generate(const std::string& prompt) {
    audit(prompt.size());
    auto r = request(addrs, key, msg("Generate", {{"prompt", prompt}}));
    if (auto s = jstr(jget(r, "s")); s && is(r, "Text")) return *s;
    fail("peer sent a malformed generate reply");
}

json RemoteBackend::chat(uint8_t, const json& body) {
    audit(body.dump().size());
    auto r = request(addrs, key, msg("Chat", {{"body", body}}));
    if (!is(r, "Chat")) fail("peer sent a malformed chat reply");
    return jget(r, "body");
}

}  // namespace ax::mesh
