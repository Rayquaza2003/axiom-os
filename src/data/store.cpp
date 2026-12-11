#include "store.hpp"

#include <blake3.h>

#include <cmath>
#include <cstring>
#include <map>

#include "gear.hpp"

namespace ax {

static const char* SCHEMA = R"(
create table if not exists meta(k text primary key, v text);
create table if not exists blobs(hash text primary key, data blob not null);
create table if not exists objects(id text primary key, size integer, created real);
create table if not exists object_chunks(obj text, ord integer, blob text, primary key(obj, ord));
create table if not exists names(path text primary key, obj text, mtime real);
create table if not exists edges(src text, type text, dst text, conf real default 1.0,
  source text default 'user', ts real, primary key(src, type, dst));
create index if not exists edges_dst on edges(dst, type);
create table if not exists tombstones(src text, type text, dst text, ts real, primary key(src, type, dst));
create table if not exists passages(id integer primary key, obj text, ord integer, text text, emb blob);
create index if not exists passages_obj on passages(obj);
create virtual table if not exists fts using fts5(text, content='passages', content_rowid='id');
create table if not exists workspaces(name text primary key, query text);
)";

std::string norm_tag(std::string_view t) {
    return lower(join(split_ws(t), "-"));
}

std::vector<std::string> passages(std::string_view text, size_t size) {
    std::vector<std::string> out;
    std::string cur;
    for (auto raw : split(text, "\n\n")) {
        auto para = trim(raw);
        if (para.empty()) continue;
        if (!cur.empty() && cur.size() + para.size() > size) out.push_back(std::exchange(cur, {}));
        if (cur.empty()) cur = para;
        else cur = cur + "\n\n" + std::string(para);
        while (cur.size() > size) {
            size_t cut = floor_boundary(cur, size);
            out.push_back(cur.substr(0, cut));
            cur = cur.substr(cut);
        }
    }
    if (!cur.empty()) out.push_back(cur);
    return out;
}

std::string blake3_hex(std::string_view data) {
    blake3_hasher h;
    blake3_hasher_init(&h);
    blake3_hasher_update(&h, data.data(), data.size());
    uint8_t out[32];
    blake3_hasher_finalize(&h, out, 32);
    return hex(out, 32);
}

std::vector<std::pair<size_t, size_t>> fastcdc(std::string_view data, size_t min, size_t avg, size_t max) {
    static constexpr uint64_t MASKS[26] = {
        0, 0, 0, 0, 0, 0x0000000001804110, 0x0000000001803110, 0x0000000018035100, 0x0000001800035300, 0x0000019000353000,
        0x0000590003530000, 0x0000d90003530000, 0x0000d90103530000, 0x0000d90303530000, 0x0000d90313530000,
        0x0000d90f03530000, 0x0000d90303537000, 0x0000d90703537000, 0x0000d90707537000, 0x0000d91707537000,
        0x0000d91747537000, 0x0000d91767537000, 0x0000d93767537000, 0x0000d93777537000, 0x0000d93777577000,
        0x0000db3777577000};
    auto bits = static_cast<size_t>(std::lround(std::log2(static_cast<double>(avg))));
    const uint64_t mask_s = MASKS[bits + 1], mask_l = MASKS[bits - 1], mask_s_ls = mask_s << 1, mask_l_ls = mask_l << 1;
    auto src = reinterpret_cast<const uint8_t*>(data.data());
    std::vector<std::pair<size_t, size_t>> out;
    size_t at = 0;
    while (at < data.size()) {
        const uint8_t* s = src + at;
        size_t remaining = data.size() - at, cut;
        if (remaining <= min) {
            cut = remaining;
        } else {
            size_t center = avg;
            if (remaining > max) remaining = max;
            else if (remaining < center) center = remaining;
            size_t index = min / 2;
            uint64_t hash = 0;
            cut = 0;
            for (; index < center / 2 && !cut; index++) {
                size_t a = index * 2;
                hash = (hash << 2) + (GEAR[s[a]] << 1);
                if (!(hash & mask_s_ls)) cut = a;
                else if (hash += GEAR[s[a + 1]], !(hash & mask_s)) cut = a + 1;
            }
            for (; index < remaining / 2 && !cut; index++) {
                size_t a = index * 2;
                hash = (hash << 2) + (GEAR[s[a]] << 1);
                if (!(hash & mask_l_ls)) cut = a;
                else if (hash += GEAR[s[a + 1]], !(hash & mask_l)) cut = a + 1;
            }
            if (!cut) cut = remaining;
        }
        if (cut == 0) break;
        out.emplace_back(at, cut);
        at += cut;
    }
    return out;
}

static std::string to_bytes(const Vec& v) {
    std::string b(v.size() * 4, '\0');
    std::memcpy(b.data(), v.data(), b.size());  // little-endian hosts only, like every Apple and x86 machine
    return b;
}

static Vec from_bytes(const Bytes& b) {
    Vec v(b.size() / 4);
    std::memcpy(v.data(), b.data(), v.size() * 4);
    return v;
}

static float cosine(const Vec& a, const Vec& b) {
    float dot = 0, na = 0, nb = 0;
    for (size_t i = 0; i < std::min(a.size(), b.size()); i++) {
        dot += a[i] * b[i];
        na += a[i] * a[i];
        nb += b[i] * b[i];
    }
    return na == 0 || nb == 0 ? 0 : dot / (std::sqrt(na) * std::sqrt(nb));
}

static std::pair<std::string, std::vector<Val>> where_clause(const Filter& f) {
    std::string sql;
    std::vector<Val> p;
    for (auto& t : f.tags) {
        sql += " and exists(select 1 from edges e where e.src=p.obj and e.type='tagged' and e.dst=?)";
        p.emplace_back("tag:" + t);
    }
    if (f.project) {
        sql += " and exists(select 1 from edges e where e.src=p.obj and e.type='in_project' and e.dst=?)";
        p.emplace_back("project:" + norm_tag(*f.project));
    }
    if (f.span) {
        sql += " and o.created>=? and o.created<?";
        p.emplace_back(f.span->first);
        p.emplace_back(f.span->second);
    }
    return {sql, p};
}

Store Store::open(const Path& path, size_t dim) {
    Db db(path);
    db.exec(SCHEMA);
    auto have = db.text("select v from meta where k='dim'");
    if (!have) db.run("insert into meta values('dim', ?)", std::to_string(dim));
    else if (*have != std::to_string(dim)) fail("store was built with {}-dim embeddings, embedder gives {}", *have, dim);
    Store s(std::move(db), path, dim);
    s.backfill_names();
    return s;
}

/// File names live in the local `names` table, which does not replicate; a `named` edge does.
/// Adds the edge for objects imported before it existed.
void Store::backfill_names() {
    auto st = db.prep("select path, obj from names n where not exists(select 1 from edges where src=n.obj and type='named')");
    std::vector<std::pair<std::string, std::string>> rows;
    while (st.step()) rows.emplace_back(st.text(0), st.text(1));
    for (auto& [path, obj] : rows) name(obj, path);
}

void Store::name(const std::string& oid, const Path& path) {
    if (path.has_filename()) link(oid, "named", "name:" + path.filename().string(), 1.0, "user");
}

std::string Store::put(std::string_view data, double created) {
    auto id = blake3_hex(data);
    if (db.exists("select 1 from objects where id=?", id)) return id;
    int64_t i = 0;
    for (auto [off, len] : fastcdc(data, 2048, 8192, 32768)) {
        auto chunk = data.substr(off, len);
        auto h = blake3_hex(chunk);
        db.run("insert or ignore into blobs values(?,?)", h, Bytes(chunk.begin(), chunk.end()));
        db.run("insert into object_chunks values(?,?,?)", id, i++, h);
    }
    db.run("insert into objects values(?,?,?)", id, static_cast<int64_t>(data.size()), created);
    return id;
}

std::string Store::get(const std::string& id) {
    auto st = db.prep("select b.data from object_chunks c join blobs b on b.hash=c.blob where c.obj=? order by c.ord");
    st.args(id);
    std::string out;
    while (st.step()) out += str(st.blob(0));
    return out;
}

bool Store::index(const std::string& oid, std::string_view text, const Embed& embed) {
    if (db.exists("select 1 from passages where obj=?", oid)) return false;
    auto ps = passages(text, 800);
    if (ps.empty()) return false;
    auto vs = embed(ps);
    for (size_t i = 0; i < ps.size() && i < vs.size(); i++) {
        db.run("insert into passages(obj, ord, text, emb) values(?,?,?,?)", oid, static_cast<int64_t>(i), ps[i], bytes(to_bytes(vs[i])));
        db.run("insert into fts(rowid, text) values(?,?)", db.last_rowid(), ps[i]);
    }
    return true;
}

size_t Store::import_dir(const Path& root, const Embed& embed, const std::optional<std::string>& project) {
    return atomic([&] { return import_inner(root, embed, project); });
}

size_t Store::import_inner(const Path& root, const Embed& embed, const std::optional<std::string>& project) {
    size_t n = 0;
    for (auto& e : platform::walk(root)) {
        auto path = platform::abspath(e.path);
        auto key = path.string();
        if (db.f64("select mtime from names where path=?", key) == e.mtime) continue;
        auto text = platform::read_text(path);
        if (!text) continue;
        auto oid = put(*text, e.mtime);
        db.run("insert or replace into names values(?,?,?)", key, oid, e.mtime);
        name(oid, path);
        index(oid, *text, embed);
        if (auto parent = path.parent_path(); parent.has_filename()) tag(oid, parent.filename().string(), 0.5, "heuristic");
        if (project) link(oid, "in_project", "project:" + norm_tag(*project), 1.0, "user");
        n++;
    }
    return n;
}

void Store::link(const std::string& src, const std::string& ty, const std::string& dst, double conf, const std::string& source) {
    db.run("insert or replace into edges values(?,?,?,?,?,?)", src, ty, dst, conf, source, platform::now());
    db.run("delete from tombstones where src=? and type=? and dst=?", src, ty, dst);
}

bool Store::unlink(const std::string& src, const std::string& ty, const std::string& dst) {
    if (db.run("delete from edges where src=? and type=? and dst=?", src, ty, dst) == 0) return false;
    db.run("insert or replace into tombstones values(?,?,?,?)", src, ty, dst, platform::now());
    return true;
}

void Store::relink(const std::string& src, const std::string& ty, const std::string& dst) {
    for (auto& d : db.texts("select dst from edges where src=? and type=? and dst<>?", src, ty, dst)) unlink(src, ty, d);
    link(src, ty, dst, 1.0, "user");
}

std::optional<std::string> Store::target(const std::string& src, const std::string& ty) {
    return db.text("select dst from edges where src=? and type=? order by ts desc limit 1", src, ty);
}

bool Store::untag(const std::string& oid, const std::string& t) {
    return unlink(oid, "tagged", "tag:" + norm_tag(t));
}

void Store::tag(const std::string& oid, const std::string& t, double conf, const std::string& source) {
    link(oid, "tagged", "tag:" + norm_tag(t), conf, source);
}

std::vector<std::string> Store::known_tags() {
    return db.texts("select distinct substr(dst,5) from edges where type='tagged'");
}

std::vector<std::pair<std::string, int64_t>> Store::top_tags(size_t n) {
    auto st = db.prep("select substr(dst,5), count(*) c from edges where type='tagged' group by dst order by c desc limit ?");
    st.args(static_cast<int64_t>(n));
    std::vector<std::pair<std::string, int64_t>> v;
    while (st.step()) v.emplace_back(st.text(0), st.i64(1));
    return v;
}

std::string Store::resolve(const std::string& x) {
    if (auto o = db.text("select obj from names where path=?", platform::abspath(x).string())) return *o;
    auto ids = db.texts("select id from objects where id like ?", x + "%");
    if (ids.size() == 1) return ids[0];
    fail("cannot resolve {} to one object", q(x));
}

std::string Store::title(const std::string& oid) {
    if (auto p = db.text("select path from names where obj=? limit 1", oid)) {
        Path path(*p);
        return path.has_filename() ? path.filename().string() : *p;
    }
    if (auto n = db.text("select substr(dst,6) from edges where src=? and type='named' order by ts desc limit 1", oid)) return *n;
    if (auto t = db.text("select text from passages where obj=? order by ord limit 1", oid)) {
        auto first = t->substr(0, t->find('\n'));
        if (first.ends_with('\r')) first.pop_back();
        return take_chars(first, 60);
    }
    return take_chars(oid, 12);
}

std::string Store::text(const std::string& oid, size_t limit) {
    return take_chars(join(db.texts("select text from passages where obj=? order by ord", oid), "\n\n"), limit);
}

int64_t Store::count_since(double t0) {
    return db.i64("select count(*) from objects where created>=?", t0).value_or(0);
}

// ponytail: linear scan over filtered passages, fine to ~1M passages; add an ANN index (sqlite-vec / HNSW)
// when that is measured to be slow.
std::vector<Hit> Store::search(const Vec* qvec, const Filter& f, size_t k) {
    auto [w, p] = where_clause(f);
    if (!qvec) {
        p.emplace_back(static_cast<int64_t>(k));
        auto st = db.prep("select p.obj, p.text from passages p join objects o on o.id=p.obj where 1" + w +
                          " group by p.obj order by o.created desc limit ?");
        st.args_list(p);
        std::vector<Hit> out;
        while (st.step()) out.push_back({st.text(0), st.text(1), 1.0f});
        return out;
    }
    if (qvec->size() != dim_) fail("query vector has {} dims, store has {}", qvec->size(), dim_);
    auto boosted = tagged_objects(f.boost);
    auto st = db.prep("select p.obj, p.text, p.emb from passages p join objects o on o.id=p.obj where 1" + w);
    st.args_list(p);
    std::map<std::string, Hit> best;
    while (st.step()) {
        auto obj = st.text(0);
        float score = cosine(*qvec, from_bytes(st.blob(2))) + (boosted.contains(obj) ? TAG_BOOST : 0.0f);
        auto it = best.find(obj);
        if (it == best.end() || score > it->second.score) best[obj] = Hit{obj, st.text(1), score};
    }
    std::vector<Hit> v;
    for (auto& [_, h] : best) v.push_back(std::move(h));
    // deterministic on ties
    std::sort(v.begin(), v.end(), [](const Hit& a, const Hit& b) { return a.score != b.score ? a.score > b.score : a.obj < b.obj; });
    if (v.size() > k) v.resize(k);
    return v;
}

std::set<std::string> Store::tagged_objects(const std::vector<std::string>& tags) {
    std::set<std::string> out;
    for (auto& t : tags)
        for (auto& s : db.texts("select src from edges where type='tagged' and dst=?", "tag:" + t)) out.insert(s);
    return out;
}

std::vector<Hit> Store::keyword(std::string_view q, const Filter& f, size_t k) {
    // tokens: runs of letters, digits and '_' (non-ASCII bytes count as letters)
    std::vector<std::string> toks;
    std::string cur;
    for (char c : lower(q)) {
        auto u = static_cast<unsigned char>(c);
        if (std::isalnum(u) || c == '_' || u >= 0x80) cur += c;
        else if (!cur.empty()) toks.push_back("\"" + std::exchange(cur, {}) + "\"");
    }
    if (!cur.empty()) toks.push_back("\"" + cur + "\"");
    if (toks.empty()) return {};
    auto [w, p] = where_clause(f);
    std::vector<Val> params{join(toks, " OR ")};
    params.insert(params.end(), p.begin(), p.end());
    params.emplace_back(static_cast<int64_t>(k * 5));
    auto st = db.prep("select p.obj, p.text, bm25(fts) s from fts join passages p on p.id=fts.rowid "
                      "join objects o on o.id=p.obj where fts match ?" + w + " order by s limit ?");
    st.args_list(params);
    std::set<std::string> seen;
    std::vector<Hit> out;
    while (st.step()) {
        auto obj = st.text(0);
        if (seen.insert(obj).second) out.push_back({obj, st.text(1), static_cast<float>(-st.f64(2))});
    }
    if (out.size() > k) out.resize(k);
    return out;
}

Path Store::snapdir() {
    auto d = (path_.has_parent_path() ? path_.parent_path() : Path(".")) / "snapshots";
    platform::makedirs(d);
    return d;
}

/// Clones the DB file. `platform::copy` is copy-on-write on APFS/btrfs, so this is O(1) in store size there.
Path Store::snapshot(const std::string& label) {
    auto path = snapdir() / std::format("{}-{}.db", static_cast<uint64_t>(platform::now() * 1000.0), norm_tag(label));
    // The write lock keeps other connections from committing mid-copy; with a rollback journal (not WAL) the
    // main file then holds exactly the last committed state.
    db.exec("BEGIN IMMEDIATE");
    try {
        platform::copy(path_, path);
    } catch (...) {
        db.exec("COMMIT");
        throw;
    }
    db.exec("COMMIT");
    return path;
}

std::vector<Path> Store::snapshots() {
    std::vector<Path> v;
    for (auto& p : platform::list_dir(snapdir()))
        if (p.extension() == ".db") v.push_back(p);
    return v;
}

void Store::rollback(const Path& snap) {
    db = Db(":memory:");  // release the file handle before overwriting
    platform::copy(snap, path_);
    *this = Store::open(path_, dim_);
}

std::vector<std::string> Store::object_ids() {
    return db.texts("select id from objects order by id");
}

std::vector<EdgeRow> Store::edge_rows() {
    auto st = db.prep("select src, type, dst, conf, source, ts from edges");
    std::vector<EdgeRow> v;
    while (st.step()) v.push_back({st.text(0), st.text(1), st.text(2), st.f64(3), st.text(4), st.f64(5)});
    return v;
}

std::vector<Tombstone> Store::tombstone_rows() {
    auto st = db.prep("select src, type, dst, ts from tombstones");
    std::vector<Tombstone> v;
    while (st.step()) v.push_back({st.text(0), st.text(1), st.text(2), st.f64(3)});
    return v;
}

ObjectBundle Store::export_object(const std::string& id) {
    auto st = db.prep("select size, created from objects where id=?");
    if (!st.args(id).step()) fail("no object {}", id);
    ObjectBundle b{id, st.i64(0), st.f64(1), {}, {}};
    auto c = db.prep("select c.blob, b.data from object_chunks c join blobs b on b.hash=c.blob where c.obj=? order by c.ord");
    c.args(id);
    while (c.step()) b.chunks.emplace_back(c.text(0), str(c.blob(1)));
    auto p = db.prep("select text, emb from passages where obj=? order by ord");
    p.args(id);
    while (p.step()) b.passages.emplace_back(p.text(0), str(p.blob(1)));
    return b;
}

void Store::import_object(const ObjectBundle& b) {
    if (db.exists("select 1 from objects where id=?", b.id)) return;
    blake3_hasher whole;
    blake3_hasher_init(&whole);
    for (auto& [h, data] : b.chunks) {
        if (blake3_hex(data) != h) fail("chunk hash mismatch in object {}", b.id);
        blake3_hasher_update(&whole, data.data(), data.size());
    }
    uint8_t out[32];
    blake3_hasher_finalize(&whole, out, 32);
    if (hex(out, 32) != b.id) fail("object {} does not match its id", b.id);
    for (auto& [_, e] : b.passages)
        if (e.size() != dim_ * 4) fail("object {} has embeddings of the wrong dimension", b.id);
    for (size_t i = 0; i < b.chunks.size(); i++) {
        db.run("insert or ignore into blobs values(?,?)", b.chunks[i].first, bytes(b.chunks[i].second));
        db.run("insert into object_chunks values(?,?,?)", b.id, static_cast<int64_t>(i), b.chunks[i].first);
    }
    db.run("insert into objects values(?,?,?)", b.id, b.size, b.created);
    for (size_t i = 0; i < b.passages.size(); i++) {
        auto& [text, emb] = b.passages[i];
        db.run("insert into passages(obj, ord, text, emb) values(?,?,?,?)", b.id, static_cast<int64_t>(i), text, bytes(emb));
        db.run("insert into fts(rowid, text) values(?,?)", db.last_rowid(), text);
    }
}

void Store::merge_edge(const EdgeRow& e) {
    db.run("insert into edges select ?1,?2,?3,?4,?5,?6 where not exists(select 1 from tombstones "
           "where src=?1 and type=?2 and dst=?3 and ts>=?6) on conflict(src, type, dst) do update set "
           "conf=excluded.conf, source=excluded.source, ts=excluded.ts where excluded.ts > edges.ts",
           e.src, e.ty, e.dst, e.conf, e.source, e.ts);
    db.run("delete from tombstones where src=? and type=? and dst=? and ts<?", e.src, e.ty, e.dst, e.ts);
}

void Store::merge_tombstone(const Tombstone& t) {
    db.run("delete from edges where src=? and type=? and dst=? and ts<=?", t.src, t.ty, t.dst, t.ts);
    db.run("insert into tombstones select ?1,?2,?3,?4 where not exists(select 1 from edges "
           "where src=?1 and type=?2 and dst=?3 and ts>?4) on conflict(src, type, dst) do update set "
           "ts=excluded.ts where excluded.ts > tombstones.ts",
           t.src, t.ty, t.dst, t.ts);
}

}  // namespace ax
