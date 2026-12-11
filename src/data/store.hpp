// P2 data plane: content-defined-chunked objects (Blake3) + relationship graph + passage vectors in one SQLite file.
//
// One transaction covers objects, edges and vectors. A snapshot is a file clone (copy-on-write on APFS/btrfs).
#pragma once
#include <set>

#include "../platform/platform.hpp"
#include "../util/db.hpp"

namespace ax {

using Path = platform::Path;
using Vec = std::vector<float>;
using Vecs = std::vector<Vec>;
using Embed = std::function<Vecs(const std::vector<std::string>&)>;

/// Added to the cosine score of objects carrying a boost tag. Small on purpose: a tag nudges, never excludes.
inline constexpr float TAG_BOOST = 0.1f;

struct Filter {
    /// Hard filter: object must carry every tag.
    std::vector<std::string> tags;
    /// Soft signal: objects carrying any of these tags rank higher (see `TAG_BOOST`).
    std::vector<std::string> boost;
    std::optional<std::string> project;
    std::optional<std::pair<double, double>> span;
};

struct Hit {
    std::string obj, text;
    float score;
};

std::string norm_tag(std::string_view t);
std::vector<std::string> passages(std::string_view text, size_t size);
std::string blake3_hex(std::string_view data);
/// Chunk boundaries of `data` (FastCDC 2020, normalization level 1): (offset, length) pairs.
std::vector<std::pair<size_t, size_t>> fastcdc(std::string_view data, size_t min, size_t avg, size_t max);

/// Everything needed to recreate one object on another device.
struct ObjectBundle {
    std::string id;
    int64_t size;
    double created;
    /// (blake3 hash, bytes) in order.
    std::vector<std::pair<std::string, std::string>> chunks;
    /// (text, embedding bytes) in order.
    std::vector<std::pair<std::string, std::string>> passages;
};

/// A deleted edge. Deletion wins ties against an edge with the same timestamp.
struct Tombstone {
    std::string src, ty, dst;
    double ts;
};

struct EdgeRow {
    std::string src, ty, dst;
    double conf;
    std::string source;
    double ts;
};

class Store {
public:
    Db db;

    static Store open(const Path& path, size_t dim);

    // objects
    std::string put(std::string_view data, double created);
    std::string get(const std::string& id);
    bool index(const std::string& oid, std::string_view text, const Embed& embed);
    /// Atomic: the whole import is one transaction.
    size_t import_dir(const Path& root, const Embed& embed, const std::optional<std::string>& project);

    // graph
    void link(const std::string& src, const std::string& ty, const std::string& dst, double conf, const std::string& source);
    /// Deletes an edge and leaves a tombstone so the deletion replicates. False if no such edge.
    bool unlink(const std::string& src, const std::string& ty, const std::string& dst);
    /// Makes `dst` the only target of (src, ty). Replaced edges leave tombstones, so the change replicates.
    void relink(const std::string& src, const std::string& ty, const std::string& dst);
    /// Newest target of (src, ty). Two devices may each have set one before syncing; the later wins.
    std::optional<std::string> target(const std::string& src, const std::string& ty);
    bool untag(const std::string& oid, const std::string& tag);
    void tag(const std::string& oid, const std::string& tag, double conf, const std::string& source);
    std::vector<std::string> known_tags();
    std::vector<std::pair<std::string, int64_t>> top_tags(size_t n);
    std::string resolve(const std::string& x);
    std::string title(const std::string& oid);
    std::string text(const std::string& oid, size_t limit);
    int64_t count_since(double t0);

    // queries
    /// Hybrid: graph/time filters in SQL, then vector rank. No `qvec` -> newest first.
    std::vector<Hit> search(const Vec* qvec, const Filter& f, size_t k);
    std::vector<Hit> keyword(std::string_view q, const Filter& f, size_t k);

    // snapshots
    Path snapshot(const std::string& label);
    std::vector<Path> snapshots();
    void rollback(const Path& snap);

    // replication (used by the mesh)
    size_t dim() const { return dim_; }
    std::vector<std::string> object_ids();
    std::vector<EdgeRow> edge_rows();
    std::vector<Tombstone> tombstone_rows();
    ObjectBundle export_object(const std::string& id);
    /// Untrusted input: verifies every hash and vector size before writing anything. Idempotent.
    void import_object(const ObjectBundle& b);
    /// Last-writer-wins per (src, type, dst); loses to a tombstone at least as new.
    void merge_edge(const EdgeRow& e);
    /// Deletes the edge unless it is strictly newer than the tombstone. Order-independent with `merge_edge`.
    void merge_tombstone(const Tombstone& t);

    /// Runs `f` in one transaction: committed if it returns, rolled back if it throws.
    template <class F>
    auto atomic(F&& f) -> decltype(f()) {
        db.exec("BEGIN");
        try {
            if constexpr (std::is_void_v<decltype(f())>) {
                f();
                db.exec("COMMIT");
            } else {
                auto v = f();
                db.exec("COMMIT");
                return v;
            }
        } catch (...) {
            try {
                db.exec("ROLLBACK");
            } catch (...) {
            }
            throw;
        }
    }

private:
    Store(Db d, Path p, size_t dim) : db(std::move(d)), path_(std::move(p)), dim_(dim) {}
    Path path_;
    size_t dim_;
    void backfill_names();
    void name(const std::string& oid, const Path& path);
    size_t import_inner(const Path& root, const Embed& embed, const std::optional<std::string>& project);
    std::set<std::string> tagged_objects(const std::vector<std::string>& tags);
    Path snapdir();
};

}  // namespace ax
