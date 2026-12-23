#include "platform.hpp"

#include <arpa/inet.h>
#include <curl/curl.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <spawn.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>

#include <cerrno>
#include <cstring>
#include <fstream>
#include <thread>

#ifdef __APPLE__
#include <mach-o/dyld.h>
#include <libproc.h>
#include <mach/mach_time.h>
#include <sys/clonefile.h>
#include <sys/resource.h>
#include <sys/sysctl.h>
#endif

extern char** environ;

namespace ax::platform {

// Writing to a closed socket or pipe returns EPIPE instead of killing the process (as Rust programs do).
static const int sigpipe_ignored = (signal(SIGPIPE, SIG_IGN), curl_global_init(CURL_GLOBAL_DEFAULT), 0);

static std::string os_err() {
    return std::strerror(errno);
}

Path home() {
    const char* h = std::getenv("AXIOM_HOME");
    Path p;
    if (h && *h) {
        p = h;
    } else {
        const char* u = std::getenv("HOME");
        if (!u) fail("HOME not set");
        p = Path(u) / ".axiom";
    }
    makedirs(p);
    return p;
}

double now() {
    using namespace std::chrono;
    return duration<double>(system_clock::now().time_since_epoch()).count();
}

void makedirs(const Path& p) {
    std::error_code ec;
    fs::create_directories(p, ec);
    if (ec) fail("{}: {}", p.string(), ec.message());
}

Path abspath(const Path& p) {
    std::error_code ec;
    Path a = fs::absolute(p, ec);
    if (ec) return p;
    // like Rust's std::path::absolute: drop `.` components and redundant separators, keep `..`
    Path out;
    for (const auto& c : a) {
        if (c == "." || c.empty()) continue;
        out /= c;
    }
    return out;
}

void copy(const Path& src, const Path& dst) {
#ifdef __APPLE__
    if (!platform::exists(dst) && clonefile(src.c_str(), dst.c_str(), 0) == 0) return;
#endif
    std::error_code ec;
    fs::copy_file(src, dst, fs::copy_options::overwrite_existing, ec);
    if (ec) fail("{}: {}", src.string(), ec.message());
}

std::vector<Path> list_dir(const Path& p) {
    std::vector<Path> v;
    std::error_code ec;
    for (fs::directory_iterator it(p, ec), end; !ec && it != end; it.increment(ec)) v.push_back(it->path());
    std::sort(v.begin(), v.end());
    return v;
}

static double mtime_of(const struct stat& st) {
#ifdef __APPLE__
    auto& t = st.st_mtimespec;
#else
    auto& t = st.st_mtim;
#endif
    // the same f64 Rust's Duration::as_secs_f64 gives, so files seen before the port are not re-read
    return static_cast<double>(t.tv_sec) + static_cast<double>(t.tv_nsec) / 1e9;
}

std::vector<Entry> walk(const Path& root) {
    std::vector<Entry> out;
    std::vector<Path> stack{root};
    while (!stack.empty()) {
        Path d = std::move(stack.back());
        stack.pop_back();
        std::error_code ec;
        for (fs::directory_iterator it(d, ec), end; !ec && it != end; it.increment(ec)) {
            const Path& p = it->path();
            struct stat st;
            if (::lstat(p.c_str(), &st) != 0) continue;
            if (S_ISDIR(st.st_mode)) {
                if (!p.filename().string().starts_with('.')) stack.push_back(p);
            } else {
                out.push_back({p, mtime_of(st)});
            }
        }
    }
    std::sort(out.begin(), out.end(), [](const Entry& a, const Entry& b) { return a.path < b.path; });
    return out;
}

std::optional<std::string> read_text(const Path& path) {
    constexpr uint64_t MAX = 2'000'000;
    std::error_code ec;
    auto len = fs::file_size(path, ec);
    if (ec || len > MAX) return std::nullopt;
    std::string s;
    try {
        s = str(read_file(path));
    } catch (const std::exception&) {
        return std::nullopt;
    }
    if (std::string_view(s).substr(0, 1024).find('\0') != std::string_view::npos || !is_utf8(s)) return std::nullopt;
    return s;
}

// --- HTTP client ---------------------------------------------------------------------------------

namespace {
struct Curl {
    CURL* h = curl_easy_init();
    curl_slist* headers = nullptr;
    std::string body;
    ~Curl() {
        curl_slist_free_all(headers);
        curl_easy_cleanup(h);
    }
    Curl(const std::string& url, const json* payload, long timeout_s) {
        if (!h) fail("{}: curl init failed", url);
        curl_easy_setopt(h, CURLOPT_URL, url.c_str());
        curl_easy_setopt(h, CURLOPT_TIMEOUT, timeout_s);
        curl_easy_setopt(h, CURLOPT_NOSIGNAL, 1L);
        curl_easy_setopt(h, CURLOPT_FAILONERROR, 1L);
        curl_easy_setopt(h, CURLOPT_FOLLOWLOCATION, 1L);
        if (payload) {
            body = payload->dump();
            headers = curl_slist_append(headers, "Content-Type: application/json");
            curl_easy_setopt(h, CURLOPT_HTTPHEADER, headers);
            curl_easy_setopt(h, CURLOPT_POSTFIELDS, body.c_str());
            curl_easy_setopt(h, CURLOPT_POSTFIELDSIZE, static_cast<long>(body.size()));
        }
    }
};
}  // namespace

json http_json(const std::string& url, const json* payload, long timeout_s) {
    Curl c(url, payload, timeout_s);
    std::string out;
    auto write = +[](char* p, size_t sz, size_t n, void* ud) -> size_t {
        static_cast<std::string*>(ud)->append(p, sz * n);
        return sz * n;
    };
    curl_easy_setopt(c.h, CURLOPT_WRITEFUNCTION, write);
    curl_easy_setopt(c.h, CURLOPT_WRITEDATA, &out);
    if (auto rc = curl_easy_perform(c.h); rc != CURLE_OK) fail("{}: {}", url, curl_easy_strerror(rc));
    auto v = try_parse_json(out);
    if (!v) fail("{}: reply is not JSON", url);
    return *v;
}

void http_lines(const std::string& url, const json& payload, long timeout_s, const std::function<bool(std::string_view)>& line) {
    Curl c(url, &payload, timeout_s);
    struct St {
        const std::function<bool(std::string_view)>* line;
        std::string buf;
        bool stopped = false;
    } st{&line};
    auto write = +[](char* p, size_t sz, size_t n, void* ud) -> size_t {
        auto* s = static_cast<St*>(ud);
        s->buf.append(p, sz * n);
        for (size_t at; (at = s->buf.find('\n')) != std::string::npos;) {
            std::string l = s->buf.substr(0, at);
            s->buf.erase(0, at + 1);
            if (!l.empty() && l.back() == '\r') l.pop_back();
            if (!(*s->line)(l)) {
                s->stopped = true;
                return 0;  // aborts the transfer
            }
        }
        return sz * n;
    };
    curl_easy_setopt(c.h, CURLOPT_WRITEFUNCTION, write);
    curl_easy_setopt(c.h, CURLOPT_WRITEDATA, &st);
    auto rc = curl_easy_perform(c.h);
    if (st.stopped) return;
    if (rc != CURLE_OK) fail("{}: {}", url, curl_easy_strerror(rc));
    if (!st.buf.empty()) line(st.buf);
}

// --- processes -------------------------------------------------------------------------------------

namespace {
struct Output {
    bool ok;
    std::string out, err;
};

/// posix_spawnp with only the given fds inherited (macOS: every other descriptor is closed in the child).
pid_t spawn(const std::vector<std::string>& argv, int in, int out, int err, const Path* cwd) {
    posix_spawn_file_actions_t fa;
    posix_spawn_file_actions_init(&fa);
    Defer d1{[&] { posix_spawn_file_actions_destroy(&fa); }};
    auto io = [&](int fd, int target) {
        if (fd >= 0) posix_spawn_file_actions_adddup2(&fa, fd, target);
#ifdef __APPLE__
        else posix_spawn_file_actions_addinherit_np(&fa, target);
#endif
    };
    io(in, 0), io(out, 1), io(err, 2);
    if (cwd) posix_spawn_file_actions_addchdir_np(&fa, cwd->c_str());
    posix_spawnattr_t at;
    posix_spawnattr_init(&at);
    Defer d2{[&] { posix_spawnattr_destroy(&at); }};
#ifdef __APPLE__
    posix_spawnattr_setflags(&at, POSIX_SPAWN_CLOEXEC_DEFAULT);
#endif
    std::vector<char*> args;
    for (auto& a : argv) args.push_back(const_cast<char*>(a.c_str()));
    args.push_back(nullptr);
    pid_t pid;
    if (posix_spawnp(&pid, args[0], &fa, &at, args.data(), environ) != 0) return -1;
    return pid;
}

void cloexec(int fd) {
    fcntl(fd, F_SETFD, FD_CLOEXEC);
}

/// Runs `argv` to its end, capturing stdout and stderr; nullopt when it cannot start.
std::optional<Output> run(const std::vector<std::string>& argv, const std::string* input = nullptr) {
    int i[2], o[2], e[2];
    if (pipe(i) || pipe(o) || pipe(e)) fail("pipe: {}", os_err());
    for (int fd : {i[0], i[1], o[0], o[1], e[0], e[1]}) cloexec(fd);
    pid_t pid = spawn(argv, i[0], o[1], e[1], nullptr);
    close(i[0]), close(o[1]), close(e[1]);
    if (pid < 0) {
        close(i[1]), close(o[0]), close(e[0]);
        return std::nullopt;
    }
    if (input) {
        for (size_t at = 0; at < input->size();) {
            auto n = write(i[1], input->data() + at, input->size() - at);
            if (n <= 0) break;
            at += n;
        }
    }
    close(i[1]);
    Output r{false, {}, {}};
    pollfd fds[2] = {{o[0], POLLIN, 0}, {e[0], POLLIN, 0}};
    int open = 2;
    char buf[65536];
    while (open > 0) {
        if (poll(fds, 2, -1) < 0 && errno != EINTR) break;
        for (int k = 0; k < 2; k++) {
            if (fds[k].fd < 0 || !(fds[k].revents & (POLLIN | POLLHUP | POLLERR))) continue;
            auto n = read(fds[k].fd, buf, sizeof buf);
            if (n > 0) {
                (k ? r.err : r.out).append(buf, n);
            } else {
                close(fds[k].fd);
                fds[k].fd = -1;
                open--;
            }
        }
    }
    int status = 0;
    while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {
    }
    r.ok = WIFEXITED(status) && WEXITSTATUS(status) == 0;
    return r;
}
}  // namespace

void at_exit(void (*f)()) {
    std::atexit(f);
}

void speak(const std::string& text) {
    for (const char* cmd : {"say", "espeak"}) {
        pid_t pid = spawn({cmd, text}, -1, -1, -1, nullptr);
        if (pid >= 0) {
            int st;
            waitpid(pid, &st, 0);
            return;
        }
    }
}

void remove_dir_all(const Path& p) {
    std::error_code ec;
    if (fs::exists(p, ec)) fs::remove_all(p);
}

void copy_tree(const Path& src, const Path& dst) {
    makedirs(dst);
    for (auto& e : fs::directory_iterator(src)) {
        auto st = e.symlink_status();
        Path to = dst / e.path().filename();
        if (fs::is_directory(st)) copy_tree(e.path(), to);
        else if (fs::is_regular_file(st)) fs::copy_file(e.path(), to, fs::copy_options::overwrite_existing);
    }
}

// --- files and randomness ---------------------------------------------------------------------------

Bytes random_bytes(size_t n) {
    // ponytail: /dev/urandom (unix only); getentropy or a platform API if a non-unix host appears
    Bytes b(n);
    std::ifstream f("/dev/urandom", std::ios::binary);
    if (!f.read(reinterpret_cast<char*>(b.data()), static_cast<std::streamsize>(n))) fail("/dev/urandom: read failed");
    return b;
}

static void write_fd(int fd, const void* data, size_t n, const Path& p) {
    auto c = static_cast<const char*>(data);
    for (size_t at = 0; at < n;) {
        auto w = ::write(fd, c + at, n - at);
        if (w < 0) {
            if (errno == EINTR) continue;
            fail("{}: {}", p.string(), os_err());
        }
        at += w;
    }
}

void write_secret(const Path& path, const Bytes& bytes) {
    int fd = ::open(path.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
    if (fd < 0) fail("{}: {}", path.string(), os_err());
    Defer d{[&] { ::close(fd); }};
    write_fd(fd, bytes.data(), bytes.size(), path);
}

void write_file(const Path& path, std::string_view bytes) {
    std::ofstream f(path, std::ios::binary | std::ios::trunc);
    if (!f || !f.write(bytes.data(), static_cast<std::streamsize>(bytes.size()))) fail("{}: cannot write", path.string());
}

void rename(const Path& from, const Path& to) {
    fs::rename(from, to);
}

std::vector<Path> walk_all(const Path& root) {
    std::vector<Path> out;
    for (auto& e : fs::directory_iterator(root)) {
        auto st = e.symlink_status();
        if (fs::is_directory(st)) {
            auto sub = walk_all(e.path());
            out.insert(out.end(), sub.begin(), sub.end());
        } else if (fs::is_regular_file(st)) {
            out.push_back(e.path());
        }
    }
    std::sort(out.begin(), out.end());  // by components, as Rust's PathBuf sorts
    return out;
}

Bytes read_file(const Path& path) {
    std::ifstream f(path, std::ios::binary);
    if (!f) fail("{}: {}", path.string(), os_err());
    return Bytes(std::istreambuf_iterator<char>(f), {});
}

bool exists(const Path& path) {
    std::error_code ec;
    return fs::exists(path, ec);
}

std::optional<Bytes> read_head(const Path& path, size_t n) {
    std::ifstream f(path, std::ios::binary);
    if (!f) return std::nullopt;
    Bytes b(n);
    f.read(reinterpret_cast<char*>(b.data()), static_cast<std::streamsize>(n));
    if (f.bad()) return std::nullopt;
    b.resize(static_cast<size_t>(f.gcount()));
    return b;
}

std::optional<uint64_t> file_len(const Path& path) {
    std::error_code ec;
    if (!fs::is_regular_file(path, ec)) return std::nullopt;
    auto n = fs::file_size(path, ec);
    return ec ? std::nullopt : std::optional<uint64_t>(n);
}

Path current_exe() {
#ifdef __APPLE__
    uint32_t n = 0;
    _NSGetExecutablePath(nullptr, &n);
    std::string buf(n, '\0');
    if (_NSGetExecutablePath(buf.data(), &n) != 0) fail("cannot find this executable");
    buf.resize(std::strlen(buf.c_str()));
    std::error_code ec;
    auto p = fs::canonical(buf, ec);
    return ec ? Path(buf) : p;
#else
    return fs::read_symlink("/proc/self/exe");
#endif
}

void spawn_thread(size_t stack, std::function<void()> f) {
    pthread_attr_t a;
    pthread_attr_init(&a);
    pthread_attr_setstacksize(&a, stack);
    pthread_attr_setdetachstate(&a, PTHREAD_CREATE_DETACHED);
    auto* fp = new std::function<void()>(std::move(f));
    pthread_t t;
    int rc = pthread_create(
        &t, &a,
        [](void* p) -> void* {
            std::unique_ptr<std::function<void()>> g(static_cast<std::function<void()>*>(p));
            (*g)();
            return nullptr;
        },
        fp);
    pthread_attr_destroy(&a);
    if (rc != 0) {
        delete fp;
        fail("pthread_create: {}", std::strerror(rc));
    }
}

// --- sockets ---------------------------------------------------------------------------------------

constexpr int NET_TIMEOUT_S = 30;

static void set_timeouts(int fd, int secs) {
    timeval tv{secs, 0};
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
}

static int prep_socket(int fd) {
    cloexec(fd);
#ifdef SO_NOSIGPIPE
    int one = 1;
    setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one);
#endif
    return fd;
}

Conn& Conn::operator=(Conn&& o) noexcept {
    if (this != &o) {
        if (fd >= 0) ::close(fd);
        fd = std::exchange(o.fd, -1);
    }
    return *this;
}

Conn::~Conn() {
    if (fd >= 0) ::close(fd);
}

void Conn::write_all(std::string_view data) {
    for (size_t at = 0; at < data.size();) {
        auto n = ::send(fd, data.data() + at, data.size() - at, 0);
        if (n < 0) {
            if (errno == EINTR) continue;
            fail("{}", errno == EAGAIN ? "timed out" : os_err());
        }
        at += n;
    }
}

void Conn::shutdown_write() {
    ::shutdown(fd, SHUT_WR);
}

static void read_exact(int fd, char* p, size_t n) {
    while (n > 0) {
        auto r = ::recv(fd, p, n, 0);
        if (r < 0 && errno == EINTR) continue;
        if (r < 0) fail("{}", errno == EAGAIN ? "timed out" : os_err());
        if (r == 0) fail("connection closed");
        p += r, n -= r;
    }
}

void Conn::send(std::string_view msg) {
    uint32_t n = static_cast<uint32_t>(msg.size());
    char len[4] = {char(n >> 24), char(n >> 16), char(n >> 8), char(n)};
    write_all(std::string_view(len, 4));
    write_all(msg);
}

std::string Conn::recv(size_t max) {
    unsigned char len[4];
    read_exact(fd, reinterpret_cast<char*>(len), 4);
    size_t n = size_t(len[0]) << 24 | size_t(len[1]) << 16 | size_t(len[2]) << 8 | len[3];
    if (n > max) fail("message of {} bytes exceeds limit {}", n, max);
    std::string b(n, '\0');
    read_exact(fd, b.data(), n);
    return b;
}

std::optional<std::string> Conn::recv_within(size_t max, std::chrono::milliseconds wait) {
    pollfd p{fd, POLLIN, 0};
    int r = poll(&p, 1, static_cast<int>(wait.count()));
    if (r < 0) fail("{}", os_err());
    if (r == 0) return std::nullopt;
    char c;
    auto n = ::recv(fd, &c, 1, MSG_PEEK);
    if (n == 0) fail("connection closed");
    if (n < 0) fail("{}", os_err());
    return recv(max);
}

std::optional<std::string> HttpRequest::header(std::string_view name) const {
    for (auto& [k, v] : headers)
        if (k == name) return v;
    return std::nullopt;
}

HttpRequest Conn::http_request(size_t max_body) {
    constexpr size_t MAX_HEAD = 16 << 10;
    std::string buf;
    size_t end = 0;
    char tmp[4096];
    while (true) {
        auto a = buf.find("\n\r\n"), b = buf.find("\n\n");
        if (a != std::string::npos || b != std::string::npos) {
            end = std::min(a == std::string::npos ? SIZE_MAX : a + 3, b == std::string::npos ? SIZE_MAX : b + 2);
            break;
        }
        if (buf.size() >= MAX_HEAD) fail("HTTP head incomplete or over 16 KiB");
        auto n = ::recv(fd, tmp, std::min(sizeof tmp, MAX_HEAD - buf.size()), 0);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) fail("HTTP head incomplete or over 16 KiB");
        buf.append(tmp, n);
    }
    std::string head = buf.substr(0, end), rest = buf.substr(end);
    auto lines = split(head, "\n");
    for (auto& l : lines)
        if (l.ends_with('\r')) l.remove_suffix(1);
    auto first = split(lines[0], " ");
    if (first.size() < 3 || !first[2].starts_with("HTTP/1.")) fail("not an HTTP/1.x request");
    HttpRequest req{std::string(first[0]), std::string(first[1]), {}, {}};
    for (size_t i = 1; i < lines.size(); i++) {
        if (lines[i].empty()) continue;
        auto c = lines[i].find(':');
        if (c == std::string_view::npos) fail("malformed HTTP header");
        req.headers.emplace_back(lower(trim(lines[i].substr(0, c))), std::string(trim(lines[i].substr(c + 1))));
    }
    if (req.header("transfer-encoding")) fail("chunked request bodies are not supported (send Content-Length)");
    auto cl = req.header("content-length").value_or("0");
    size_t len = 0;
    if (cl.empty() || cl.find_first_not_of("0123456789") != std::string::npos || cl.size() > 19) fail("bad Content-Length");
    len = std::stoull(cl);
    if (len > max_body) fail("body of {} bytes exceeds limit {}", len, max_body);
    if (auto e = req.header("expect"); e && lower(*e) == "100-continue") write_all("HTTP/1.1 100 Continue\r\n\r\n");
    // grows as bytes arrive: a client announcing a large body must also send it
    req.body = rest.substr(0, len);
    while (req.body.size() < len) {
        auto n = ::recv(fd, tmp, std::min(sizeof tmp, len - req.body.size()), 0);
        if (n < 0 && errno == EINTR) continue;
        if (n < 0) fail("{}", os_err());
        if (n == 0) break;
        req.body.append(tmp, n);
    }
    if (req.body.size() < len) fail("body shorter than Content-Length");
    return req;
}

static const char* reason(int status) {
    switch (status) {
        case 200: return "OK";
        case 400: return "Bad Request";
        case 401: return "Unauthorized";
        case 404: return "Not Found";
        case 503: return "Service Unavailable";
        default: return "Error";
    }
}

void Conn::http_respond(int status, std::string_view content_type, std::string_view body) {
    write_all(std::format("HTTP/1.1 {} {}\r\nContent-Type: {}\r\nContent-Length: {}\r\nConnection: close\r\n\r\n", status,
                          reason(status), content_type, body.size()));
    write_all(body);
}

void Conn::http_start(int status, std::string_view content_type) {
    write_all(std::format("HTTP/1.1 {} {}\r\nContent-Type: {}\r\nTransfer-Encoding: chunked\r\nConnection: close\r\n\r\n",
                          status, reason(status), content_type));
}

void Conn::http_chunk(std::string_view data) {
    write_all(std::format("{:x}\r\n", data.size()) + std::string(data) + "\r\n");
}

Listener::~Listener() {
    if (fd >= 0) ::close(fd);
}

/// (host, port) of "host:port" or "[v6]:port".
static std::pair<std::string, std::string> host_port(const std::string& addr) {
    auto c = addr.rfind(':');
    if (c == std::string::npos) fail("{}: invalid socket address", addr);
    std::string host = addr.substr(0, c), port = addr.substr(c + 1);
    if (host.size() >= 2 && host.front() == '[' && host.back() == ']') host = host.substr(1, host.size() - 2);
    return {host, port};
}

static std::string sockaddr_str(const sockaddr* sa) {
    char ip[INET6_ADDRSTRLEN] = {};
    if (sa->sa_family == AF_INET) {
        auto* a = reinterpret_cast<const sockaddr_in*>(sa);
        inet_ntop(AF_INET, &a->sin_addr, ip, sizeof ip);
        return std::format("{}:{}", ip, ntohs(a->sin_port));
    }
    auto* a = reinterpret_cast<const sockaddr_in6*>(sa);
    inet_ntop(AF_INET6, &a->sin6_addr, ip, sizeof ip);
    return std::format("[{}]:{}", ip, ntohs(a->sin6_port));
}

std::string Listener::local_addr() const {
    sockaddr_storage ss{};
    socklen_t n = sizeof ss;
    if (getsockname(fd, reinterpret_cast<sockaddr*>(&ss), &n) != 0) fail("getsockname: {}", os_err());
    return sockaddr_str(reinterpret_cast<sockaddr*>(&ss));
}

Conn Listener::accept() const {
    sockaddr_storage ss{};
    socklen_t n = sizeof ss;
    int c;
    while ((c = ::accept(fd, reinterpret_cast<sockaddr*>(&ss), &n)) < 0 && errno == EINTR) {
    }
    if (c < 0) fail("accept: {}", os_err());
    prep_socket(c);
    // TCP peers get a timeout; local clients (axion's socket) may wait as long as a generation takes
    if (ss.ss_family != AF_UNIX) set_timeouts(c, NET_TIMEOUT_S);
    return Conn(c);
}

Listener listen(const std::string& addr) {
    auto [host, port] = host_port(addr);
    addrinfo hints{}, *res = nullptr;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_flags = AI_PASSIVE;
    if (int rc = getaddrinfo(host.empty() ? nullptr : host.c_str(), port.c_str(), &hints, &res); rc != 0)
        fail("{}: {}", addr, gai_strerror(rc));
    Defer d{[&] { freeaddrinfo(res); }};
    std::string err = "resolves to no address";
    for (auto* a = res; a; a = a->ai_next) {
        int fd = socket(a->ai_family, a->ai_socktype, a->ai_protocol);
        if (fd < 0) continue;
        prep_socket(fd);
        int one = 1;
        setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
        if (::bind(fd, a->ai_addr, a->ai_addrlen) == 0 && ::listen(fd, 128) == 0) return Listener(fd);
        err = os_err();
        ::close(fd);
    }
    fail("{}: {}", addr, err);
}

Conn dial(const std::string& addr) {
    auto [host, port] = host_port(addr);
    addrinfo hints{}, *res = nullptr;
    hints.ai_socktype = SOCK_STREAM;
    if (int rc = getaddrinfo(host.c_str(), port.c_str(), &hints, &res); rc != 0) fail("{}: {}", addr, gai_strerror(rc));
    Defer d{[&] { freeaddrinfo(res); }};
    std::string last = std::format("{}: resolves to no address", addr);
    for (auto* a = res; a; a = a->ai_next) {
        int fd = socket(a->ai_family, a->ai_socktype, a->ai_protocol);
        if (fd < 0) continue;
        prep_socket(fd);
        int fl = fcntl(fd, F_GETFL);
        fcntl(fd, F_SETFL, fl | O_NONBLOCK);
        int rc = ::connect(fd, a->ai_addr, a->ai_addrlen);
        if (rc != 0 && errno == EINPROGRESS) {
            pollfd p{fd, POLLOUT, 0};
            rc = poll(&p, 1, 5000);
            if (rc == 0) {
                errno = ETIMEDOUT;
                rc = -1;
            } else if (rc > 0) {
                int e = 0;
                socklen_t n = sizeof e;
                getsockopt(fd, SOL_SOCKET, SO_ERROR, &e, &n);
                errno = e;
                rc = e ? -1 : 0;
            }
        }
        if (rc == 0) {
            fcntl(fd, F_SETFL, fl);
            int one = 1;
            setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
            set_timeouts(fd, NET_TIMEOUT_S);
            return Conn(fd);
        }
        last = std::format("{}: {}", addr, os_err());
        ::close(fd);
    }
    throw Error(last);
}

void splice(Conn a, Conn b) {
    auto pump = [](int from, int to) {
        char buf[65536];
        while (true) {
            auto n = ::recv(from, buf, sizeof buf, 0);
            if (n < 0 && errno == EINTR) continue;
            if (n <= 0) break;
            bool ok = true;
            for (ssize_t at = 0; at < n && ok;) {
                auto w = ::send(to, buf + at, n - at, 0);
                if (w < 0 && errno == EINTR) continue;
                ok = w > 0;
                at += w;
            }
            if (!ok) break;
        }
        ::shutdown(to, SHUT_WR);
    };
    std::thread t(pump, a.raw(), b.raw());
    pump(b.raw(), a.raw());
    t.join();
}

static sockaddr_un unix_addr(const Path& path) {
    sockaddr_un sa{};
    sa.sun_family = AF_UNIX;
    if (path.string().size() >= sizeof sa.sun_path) fail("{}: path too long for a unix socket (keep AXIOM_HOME short)", path.string());
    std::strncpy(sa.sun_path, path.c_str(), sizeof sa.sun_path - 1);
    return sa;
}

Listener listen_local(const Path& path) {
    bool live = false;
    try {
        dial_local(path);
        live = true;
    } catch (const Error&) {
    }
    if (live) fail("{} is in use (already running?)", path.string());
    ::unlink(path.c_str());
    auto sa = unix_addr(path);
    int fd = prep_socket(socket(AF_UNIX, SOCK_STREAM, 0));
    if (::bind(fd, reinterpret_cast<sockaddr*>(&sa), sizeof sa) != 0 || ::listen(fd, 128) != 0) {
        std::string e = os_err();
        ::close(fd);
        fail("{}: {}", path.string(), e);
    }
    ::chmod(path.c_str(), 0600);
    return Listener(fd);
}

Conn dial_local(const Path& path) {
    auto sa = unix_addr(path);
    int fd = prep_socket(socket(AF_UNIX, SOCK_STREAM, 0));
    if (::connect(fd, reinterpret_cast<sockaddr*>(&sa), sizeof sa) != 0) {
        std::string e = os_err();
        ::close(fd);
        fail("{}: {}", path.string(), e);
    }
    return Conn(fd);
}

// --- login services ---------------------------------------------------------------------------------

static Path launch_agent(const std::string& label) {
    const char* h = std::getenv("HOME");
    if (!h) fail("HOME not set");
    return Path(h) / "Library/LaunchAgents" / (label + ".plist");
}

static void launchctl(const std::vector<std::string>& args) {
    std::vector<std::string> argv{"/bin/launchctl"};
    argv.insert(argv.end(), args.begin(), args.end());
    auto o = run(argv);
    if (!o) fail("launchctl: cannot run");
    if (!o->ok) fail("launchctl {}: {}", join(args, " "), trim(o->err));
}

Path service_install(const std::string& label, const Path& program, const std::vector<std::pair<std::string, std::string>>& env,
                     const Path& log) {
#ifndef __APPLE__
    fail("login services are macOS-only for now (launchd)");
#endif
    auto esc = [](const std::string& v) { return replace_all(replace_all(replace_all(v, "&", "&amp;"), "<", "&lt;"), ">", "&gt;"); };
    auto s = [&](const std::string& v) { return "<string>" + esc(v) + "</string>"; };
    std::string envs;
    for (auto& [k, v] : env) envs += "<key>" + esc(k) + "</key>" + s(v);
    std::string plist = std::format(
        "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
        "<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" \"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">\n"
        "<plist version=\"1.0\"><dict>\n"
        "<key>Label</key>{}\n<key>ProgramArguments</key><array>{}</array>\n"
        "<key>EnvironmentVariables</key><dict>{}</dict>\n"
        "<key>RunAtLoad</key><true/>\n<key>KeepAlive</key><true/>\n"
        "<key>StandardOutPath</key>{}\n<key>StandardErrorPath</key>{}\n"
        "</dict></plist>\n",
        s(label), s(program.string()), envs, s(log.string()), s(log.string()));
    Path path = launch_agent(label);
    makedirs(path.parent_path());
    write_file(path, plist);
    std::string domain = std::format("gui/{}", getuid());
    try {
        launchctl({"bootout", domain + "/" + label});  // a previous install, if any
    } catch (const Error&) {
    }
    // bootout returns before a slow service (axion freeing a model) is gone, and bootstrap fails until it is;
    // launchd kills it after 20 s at the latest
    for (int i = 0; i < 250; i++) {
        auto o = run({"/bin/launchctl", "print", domain + "/" + label});
        if (!o || !o->ok) break;
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
    launchctl({"bootstrap", domain, path.string()});
    return path;
}

bool service_uninstall(const std::string& label) {
    Path path = launch_agent(label);
    if (!platform::exists(path)) return false;
    try {
        launchctl({"bootout", std::format("gui/{}/{}", getuid(), label)});
    } catch (const Error&) {
    }
    fs::remove(path);
    return true;
}

// --- clipboard --------------------------------------------------------------------------------------

std::string clipboard_get() {
    for (auto& c : std::vector<std::vector<std::string>>{{"pbpaste"}, {"wl-paste", "--no-newline"}, {"xclip", "-selection", "clipboard", "-o"}})
        if (auto o = run(c); o && o->ok) return lossy(o->out);
    fail("no clipboard tool found (pbpaste, wl-paste or xclip)");
}

void clipboard_set(const std::string& text) {
    for (auto& c : std::vector<std::vector<std::string>>{{"pbcopy"}, {"wl-copy"}, {"xclip", "-selection", "clipboard"}})
        if (auto o = run(c, &text); o && o->ok) return;
    fail("no clipboard tool found (pbcopy, wl-copy or xclip)");
}

// --- sandboxed child processes ----------------------------------------------------------------------

struct Proc::Impl {
    pid_t pid;
    int in;
    Receiver<std::string> lines;
    bool reaped = false;
    std::optional<int> code;
};

Proc::Proc(std::unique_ptr<Impl> i) : p(std::move(i)) {}
Proc::Proc(Proc&&) noexcept = default;

Proc::~Proc() {
    if (!p) return;
    ::close(p->in);
    if (!p->reaped) {
        ::kill(p->pid, SIGKILL);
        int st;
        waitpid(p->pid, &st, 0);
    }
}

void Proc::send_line(std::string_view line) {
    std::string l = std::string(line) + "\n";
    for (size_t at = 0; at < l.size();) {
        auto n = ::write(p->in, l.data() + at, l.size() - at);
        if (n < 0 && errno == EINTR) continue;
        if (n < 0) fail("{}", os_err());
        at += n;
    }
}

std::optional<std::string> Proc::recv_line(std::chrono::milliseconds timeout) {
    return p->lines.recv_for(timeout);
}

std::optional<int> Proc::finish() {
    auto code = [](int st) { return WIFEXITED(st) ? std::optional(WEXITSTATUS(st)) : std::nullopt; };
    for (int i = 0; i < 20; i++) {
        int st;
        if (waitpid(p->pid, &st, WNOHANG) == p->pid) {
            p->reaped = true;
            return code(st);
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
    ::kill(p->pid, SIGKILL);
    int st;
    p->reaped = true;
    return waitpid(p->pid, &st, 0) == p->pid ? code(st) : std::nullopt;
}

static std::string sbpath(const Path& p) {
    std::error_code ec;
    Path c = fs::canonical(p, ec);
    return replace_all(replace_all((ec ? p : c).string(), "\\", "\\\\"), "\"", "\\\"");
}

// ponytail: deny-list profile on macOS. A full allow-list needs per-interpreter paths; fails closed when the
// host has no sandbox, never runs the app unconfined.
Proc spawn_sandboxed(const std::vector<std::string>& cmd, const Path& cwd, const Path& hidden) {
    std::vector<std::string> argv;
    if (platform::exists("/usr/bin/sandbox-exec")) {
        argv = {"/usr/bin/sandbox-exec", "-p",
                std::format("(version 1)(allow default)(deny network*)(deny file-write*)"
                            "(allow file-write* (literal \"/dev/null\") (literal \"/dev/tty\"))"
                            "(deny file-read* (subpath \"{}\"))(allow file-read* (subpath \"{}\"))",
                            sbpath(hidden), sbpath(cwd))};
    } else if (auto bwrap = platform::exists("/usr/bin/bwrap") ? "/usr/bin/bwrap" : platform::exists("/bin/bwrap") ? "/bin/bwrap" : nullptr) {
        auto h = fs::canonical(hidden).string(), c = fs::canonical(cwd).string();
        argv = {bwrap, "--ro-bind", "/", "/", "--dev", "/dev", "--proc", "/proc", "--tmpfs", h, "--ro-bind", c, c,
                "--unshare-net", "--unshare-pid", "--die-with-parent", "--new-session", "--"};
    } else {
        fail("no OS sandbox available on this host (refusing to run app unconfined)");
    }
    argv.insert(argv.end(), cmd.begin(), cmd.end());
    int i[2], o[2];
    if (pipe(i) || pipe(o)) fail("pipe: {}", os_err());
    for (int fd : {i[0], i[1], o[0], o[1]}) cloexec(fd);
    pid_t pid = spawn(argv, i[0], o[1], -1, &cwd);
    close(i[0]), close(o[1]);
    if (pid < 0) {
        close(i[1]), close(o[0]);
        fail("{}: cannot start", argv[0]);
    }
    auto [tx, rx] = channel<std::string>();
    std::thread([fd = o[0], tx = std::move(tx)] {
        std::string buf;
        char b[4096];
        while (true) {
            auto n = ::read(fd, b, sizeof b);
            if (n < 0 && errno == EINTR) continue;
            if (n <= 0) break;
            buf.append(b, n);
            for (size_t at; (at = buf.find('\n')) != std::string::npos;) {
                std::string l = buf.substr(0, at);
                buf.erase(0, at + 1);
                if (!l.empty() && l.back() == '\r') l.pop_back();
                if (!tx.send(lossy(l))) {
                    ::close(fd);
                    return;
                }
            }
        }
        if (!buf.empty()) tx.send(lossy(buf));
        ::close(fd);
    }).detach();
    auto impl = std::make_unique<Proc::Impl>(Proc::Impl{pid, i[1], std::move(rx)});
    return Proc(std::move(impl));
}

// --- process accounting -----------------------------------------------------------------------------

std::map<int, ProcStat> proc_stats() {
#ifdef __APPLE__
    std::vector<int> pids(1 << 14);
    int n = proc_listallpids(pids.data(), static_cast<int>(pids.size() * sizeof(int)));
    if (n < 0) fail("proc_listallpids failed");
    mach_timebase_info_data_t tb{1, 1};
    mach_timebase_info(&tb);
    std::map<int, ProcStat> out;
    for (int k = 0; k < n && k < static_cast<int>(pids.size()); k++) {
        int pid = pids[k];
        if (pid <= 0) continue;
        rusage_info_v6 ri{};
        if (proc_pid_rusage(pid, RUSAGE_INFO_V6, reinterpret_cast<rusage_info_t*>(&ri)) != 0) continue;
        char name[64] = {};
        int len = std::max(0, proc_name(pid, name, sizeof name));
        unsigned __int128 ticks = static_cast<unsigned __int128>(ri.ri_user_time) + ri.ri_system_time;  // mach ticks
        out[pid] = ProcStat{lossy(std::string_view(name, std::min<size_t>(len, sizeof name))),
                            static_cast<uint64_t>(ticks * tb.numer / std::max<uint32_t>(tb.denom, 1)), ri.ri_energy_nj,
                            ri.ri_phys_footprint, ri.ri_neural_footprint};
    }
    return out;
#else
    fail("process accounting is macOS-only for now");
#endif
}

std::map<int, std::pair<uint64_t, std::string>> gpu_ns() {
    auto o = run({"/usr/sbin/ioreg", "-l", "-w0", "-r", "-c", "IOAccelerator"});
    if (!o) fail("ioreg: cannot run");
    return parse_gpu_ns(lossy(o->out));
}

std::map<int, std::pair<uint64_t, std::string>> parse_gpu_ns(std::string_view ioreg) {
    std::map<int, std::pair<uint64_t, std::string>> out;
    auto entries = split(ioreg, "+-o ");
    for (size_t k = 1; k < entries.size(); k++) {
        auto parts = split(entries[k], "\"IOUserClientCreator\" = \"pid ");
        if (parts.size() < 2) continue;
        auto seg = parts[1];
        auto c = seg.find(", ");
        if (c == std::string_view::npos) continue;
        auto pid_s = seg.substr(0, c), rest = seg.substr(c + 2);
        if (pid_s.empty() || pid_s.find_first_not_of("-0123456789") != std::string_view::npos) continue;
        int pid = std::stoi(std::string(pid_s));
        uint64_t ns = 0;
        auto times = split(entries[k], "\"accumulatedGPUTime\"=");
        for (size_t t = 1; t < times.size(); t++) {
            size_t d = 0;
            while (d < times[t].size() && std::isdigit(static_cast<unsigned char>(times[t][d]))) d++;
            if (d > 0) ns += std::stoull(std::string(times[t].substr(0, d)));
        }
        auto [it, fresh] = out.try_emplace(pid, 0, std::string(rest.substr(0, rest.find('"'))));
        it->second.first += ns;
    }
    return out;
}

std::map<int, std::string> command_lines() {
    auto o = run({"/bin/ps", "-axo", "pid=,command="});
    if (!o) fail("ps: cannot run");
    std::map<int, std::string> out;
    for (auto l : split(lossy(o->out), "\n")) {
        while (!l.empty() && l.front() == ' ') l.remove_prefix(1);
        auto sp = l.find(' ');
        if (sp == std::string_view::npos) continue;
        try {
            out[std::stoi(std::string(l.substr(0, sp)))] = std::string(trim(l.substr(sp + 1)));
        } catch (const std::exception&) {
        }
    }
    return out;
}

std::vector<std::pair<int, Path>> open_files(const std::vector<int>& pids) {
    if (pids.empty()) return {};
    std::vector<std::string> list;
    for (int p : pids) list.push_back(std::to_string(p));
    // lsof exits non-zero when a pid is gone; what it printed still holds
    auto o = run({"/usr/sbin/lsof", "-a", "-n", "-P", "-F", "pn", "-p", join(list, ",")});
    if (!o) fail("lsof: cannot run");
    int pid = 0;
    std::vector<std::pair<int, Path>> out;
    for (auto l : split(lossy(o->out), "\n")) {
        if (l.empty()) continue;
        auto v = l.substr(1);
        if (l[0] == 'p') {
            try {
                pid = std::stoi(std::string(v));
            } catch (const std::exception&) {
                pid = 0;
            }
        } else if (l[0] == 'n' && v.starts_with('/')) {
            out.emplace_back(pid, Path(std::string(v)));
        }
    }
    return out;
}

// --- memory -------------------------------------------------------------------------------------------

#ifdef __APPLE__
template <class T>
static std::optional<T> sysctl_num(const char* name) {
    T v{};
    size_t n = sizeof v;
    if (sysctlbyname(name, &v, &n, nullptr, 0) != 0) return std::nullopt;
    return v;
}
#endif

Memory memory() {
#ifdef __APPLE__
    auto total = sysctl_num<uint64_t>("hw.memsize");
    if (!total) fail("sysctl hw.memsize: no number");
    auto o = run({"/usr/bin/vm_stat"});
    uint64_t level = *total / 100 * std::min<int>(sysctl_num<int>("kern.memorystatus_level").value_or(0), 100);
    return Memory{*total, std::max(level, o ? parse_vm_stat(o->out) : 0),
                  static_cast<uint8_t>(sysctl_num<int>("kern.memorystatus_vm_pressure_level").value_or(1))};
#else
    fail("memory accounting is macOS-only for now");
#endif
}

uint8_t memory_pressure() {
#ifdef __APPLE__
    return static_cast<uint8_t>(sysctl_num<int>("kern.memorystatus_vm_pressure_level").value_or(1));
#else
    return 1;
#endif
}

uint64_t parse_vm_stat(std::string_view out) {
    uint64_t page = 4096;
    if (auto p = out.find("page size of "); p != std::string_view::npos) {
        auto r = out.substr(p + 13);
        try {
            page = std::stoull(std::string(r.substr(0, r.find(' '))));
        } catch (const std::exception&) {
        }
    }
    auto pages = [&](std::string_view name) -> uint64_t {
        for (auto l : split(out, "\n")) {
            if (!l.starts_with(name)) continue;
            auto v = trim(l.substr(name.size()));
            while (v.ends_with('.')) v.remove_suffix(1);
            try {
                return std::stoull(std::string(v));
            } catch (const std::exception&) {
                return 0;
            }
        }
        return 0;
    };
    uint64_t sum = 0;
    for (auto n : {"Pages free:", "Pages inactive:", "Pages speculative:", "Pages purgeable:"}) sum += pages(n);
    return page * sum;
}

}  // namespace ax::platform
