// P4 mesh: encrypted two-device replication of the object store and graph. See mesh.cpp.
#pragma once
#include <array>

#include "../ai/ai.hpp"

namespace ax::mesh {

using Key = std::array<uint8_t, 32>;

struct Stats {
    size_t objects_in = 0, objects_out = 0, edges_in = 0;
    /// Broker jobs run for the peer (the credit it used on this device).
    size_t jobs = 0;
    bool operator==(const Stats&) const = default;
    /// "Stats { objects_in: 1, ... }", as the Rust build printed it.
    std::string debug() const;
};

Path key_path(const Path& home);
Key load_or_create_key(const Path& home);
std::string key_to_hex(const Key& k);
/// Install a key copied from another device. Refuses to overwrite an existing key.
void join(const Path& home, const std::string& hex);

/// Run a relay: parks serving devices by room and pipes each dialer to the matching one. Never returns.
void relay(const platform::Listener& l);
/// Dial a peer (comma-separated addresses fail over in order) and make both stores equal.
Stats sync(const std::string& addrs, Store& store, const Key& key);
/// Accept one peer and sync with it (or run its broker job if `nrm` is given).
Stats serve_one(const platform::Listener& l, Store& store, const Key& key, Nrm* nrm);
/// Park at a relay until a peer arrives (nullopt after `wait` with no peer), then serve it.
std::optional<Stats> serve_relay(const std::string& relay, Store& store, const Key& key, Nrm* nrm, std::chrono::milliseconds wait);
/// Play `text` on a peer's speakers (audio routing).
void remote_speak(const std::string& addrs, const Key& key, const std::string& text);

/// BLAKE2s-256 (Noise's hash), exposed for its test vectors.
std::array<uint8_t, 32> blake2s(std::string_view data);

/// An `NpuBackend` that runs every job on a peer device. `audit(bytes)` is called before each send.
class RemoteBackend : public NpuBackend {
    std::string addrs;
    Key key;
    size_t dim_;
    bool llm_;
    std::function<void(size_t)> audit;

public:
    RemoteBackend(std::string addrs, Key key, size_t dim, bool llm, std::function<void(size_t)> audit)
        : addrs(std::move(addrs)), key(key), dim_(dim), llm_(llm), audit(std::move(audit)) {}
    static std::shared_ptr<RemoteBackend> connect(const std::string& addrs, const Key& key, std::function<void(size_t)> audit);
    size_t dim() const override { return dim_; }
    Vecs embed(const std::vector<std::string>& texts) override;
    bool has_llm() const override { return llm_; }
    std::string generate(const std::string& prompt) override;
    json chat(uint8_t tier, const json& body) override;
};

}  // namespace ax::mesh
