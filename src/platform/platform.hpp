// All OS access lives here. Other modules call this, never std::filesystem, processes or sockets directly.
//
// Porting to another kernel = rewrite this module only.
#pragma once
#include <chrono>
#include <filesystem>
#include <map>
#include <memory>

#include "../util/util.hpp"

namespace ax::platform {

namespace fs = std::filesystem;
using Path = fs::path;

Path home();
double now();
void makedirs(const Path& p);
Path abspath(const Path& p);
/// Copy-on-write clone where the file system allows (APFS), else a byte copy; overwrites `dst`.
void copy(const Path& src, const Path& dst);
std::vector<Path> list_dir(const Path& p);

struct Entry {
    Path path;
    double mtime;
};
/// Every file under `root`, skipping dot-directories.
std::vector<Entry> walk(const Path& root);
/// Raw bytes and text of a small UTF-8 file; nullopt for anything else.
std::optional<std::string> read_text(const Path& path);

/// Raw transport. Callers decide whether the destination is local or must go through the egress firewall.
json http_json(const std::string& url, const json* payload, long timeout_s);
/// POSTs `payload` and hands each line of the response to `line` as it arrives, until `line` returns false
/// or the response ends. Stopping early closes the connection, which tells the server to stop as well.
void http_lines(const std::string& url, const json& payload, long timeout_s, const std::function<bool(std::string_view)>& line);

/// Runs `f` at normal process exit, before exit handlers registered earlier.
void at_exit(void (*f)());
/// Text-to-speech through the host. Best effort: silent if no synthesizer exists.
void speak(const std::string& text);
void remove_dir_all(const Path& p);
/// Recursive copy that skips symlinks (never follows a link out of the source tree).
void copy_tree(const Path& src, const Path& dst);

/// Cryptographic random bytes from the OS.
Bytes random_bytes(size_t n);
/// Creates `path` (mode 0600); fails if it exists.
void write_secret(const Path& path, const Bytes& bytes);
void write_file(const Path& path, std::string_view bytes);
void rename(const Path& from, const Path& to);
/// Every regular file under `root`, dot-entries included, symlinks skipped, sorted by path components.
std::vector<Path> walk_all(const Path& root);
Bytes read_file(const Path& path);
bool exists(const Path& path);
/// Up to `n` leading bytes of a file; nullopt if it cannot be read.
std::optional<Bytes> read_head(const Path& path, size_t n);
/// Size of a regular file; nullopt for anything else.
std::optional<uint64_t> file_len(const Path& path);
/// Absolute path of this program's executable.
Path current_exe();
/// Starts `f` on a thread with a `stack`-byte stack, detached.
void spawn_thread(size_t stack, std::function<void()> f);

// --- sockets ----------------------------------------------------------------------------------

struct HttpRequest {
    std::string method, path;
    /// Names lowercased.
    std::vector<std::pair<std::string, std::string>> headers;
    std::string body;
    std::optional<std::string> header(std::string_view name) const;
};

/// TCP or unix stream: length-prefixed messages (mesh, axion's socket), or one HTTP request and response.
class Conn {
    int fd = -1;

public:
    explicit Conn(int f) : fd(f) {}
    Conn(Conn&& o) noexcept : fd(std::exchange(o.fd, -1)) {}
    Conn& operator=(Conn&& o) noexcept;
    Conn(const Conn&) = delete;
    ~Conn();
    int raw() const { return fd; }

    void send(std::string_view msg);
    /// Reads one message; rejects anything larger than `max` bytes before allocating.
    std::string recv(size_t max);
    /// Like `recv`, but nullopt if nothing arrives within `wait`.
    std::optional<std::string> recv_within(size_t max, std::chrono::milliseconds wait);
    /// Reads one HTTP/1.x request: head capped at 16 KiB, body at `max_body`. No chunked bodies.
    HttpRequest http_request(size_t max_body);
    /// Writes a whole response; the connection closes after it (no keep-alive).
    void http_respond(int status, std::string_view content_type, std::string_view body);
    /// Starts a response whose body follows in `http_chunk` calls (chunked transfer encoding).
    void http_start(int status, std::string_view content_type);
    /// Sends one piece of a started response at once; an empty piece ends it. Throws once the client is gone.
    void http_chunk(std::string_view data);
    void write_all(std::string_view data);
    void shutdown_write();
};

class Listener {
    int fd = -1;

public:
    explicit Listener(int f) : fd(f) {}
    Listener(Listener&& o) noexcept : fd(std::exchange(o.fd, -1)) {}
    Listener(const Listener&) = delete;
    ~Listener();
    std::string local_addr() const;
    Conn accept() const;
};

Listener listen(const std::string& addr);
/// Connects to the first reachable address `addr` resolves to, 5 s per attempt.
Conn dial(const std::string& addr);
/// Pipes bytes both ways between two connections until either side closes.
void splice(Conn a, Conn b);

/// Unix socket, mode 0600 so only its owner can connect. Binds `path`, replacing a stale socket file;
/// fails while a live listener owns it.
Listener listen_local(const Path& path);
Conn dial_local(const Path& path);

// --- login services ----------------------------------------------------------------------------

/// Runs `program` at login and restarts it if it exits (a macOS LaunchAgent), starting it now.
Path service_install(const std::string& label, const Path& program, const std::vector<std::pair<std::string, std::string>>& env,
                     const Path& log);
/// Stops the service and removes it from login. False if it was not installed.
bool service_uninstall(const std::string& label);

std::string clipboard_get();
void clipboard_set(const std::string& text);

// --- sandboxed child processes -----------------------------------------------------------------

/// A child process spoken to in newline-delimited text. Killed on destruction.
class Proc {
public:
    struct Impl;

private:
    std::unique_ptr<Impl> p;

public:
    explicit Proc(std::unique_ptr<Impl> i);
    Proc(Proc&&) noexcept;
    ~Proc();
    void send_line(std::string_view line);
    /// nullopt on EOF (app exited or closed stdout) or timeout.
    std::optional<std::string> recv_line(std::chrono::milliseconds timeout);
    /// Exit code once the child has stopped; a child still running after ~2 s is killed (nullopt).
    std::optional<int> finish();
};

/// Run `cmd` (working directory `cwd`) under the OS sandbox: no network, no file writes, no reads of `hidden`
/// except `cwd` itself. macOS: sandbox-exec. Linux: bubblewrap.
Proc spawn_sandboxed(const std::vector<std::string>& cmd, const Path& cwd, const Path& hidden);

// --- process accounting ------------------------------------------------------------------------

/// Cumulative counters of one process.
struct ProcStat {
    std::string name;
    uint64_t cpu_ns = 0;
    /// CPU energy only: macOS attributes no GPU energy to processes.
    uint64_t cpu_energy_nj = 0;
    /// Memory charged to the process; on unified memory this includes its GPU buffers.
    uint64_t footprint = 0;
    /// Neural Engine memory.
    uint64_t neural = 0;
};
/// Counters of every process this user may inspect.
std::map<int, ProcStat> proc_stats();
/// Cumulative GPU busy time (ns) and name per process, from the IOKit registry.
std::map<int, std::pair<uint64_t, std::string>> gpu_ns();
std::map<int, std::pair<uint64_t, std::string>> parse_gpu_ns(std::string_view ioreg);
/// Command line of every process, by pid.
std::map<int, std::string> command_lines();
/// Files that `pids` have open or memory-mapped, as (pid, path).
std::vector<std::pair<int, Path>> open_files(const std::vector<int>& pids);

struct Memory {
    uint64_t total = 0;
    /// What a new allocation can get without pushing other programs to swap.
    uint64_t available = 0;
    /// The kernel's memory pressure: 1 normal, 2 warning, 4 critical.
    uint8_t pressure = 1;
};
Memory memory();
uint8_t memory_pressure();
uint64_t parse_vm_stat(std::string_view out);

}  // namespace ax::platform
