// Tiny test support: CHECK aborts the test with the failed condition, a temp dir that cleans up after itself.
#pragma once
#include <sys/time.h>
#include <unistd.h>

#include <filesystem>
#include <fstream>
#include <iostream>
#include <thread>

#include "shell/shell.hpp"

inline void check_impl(bool ok, const char* cond, const char* file, int line, const std::string& msg = "") {
    if (ok) return;
    std::cerr << file << ":" << line << ": CHECK(" << cond << ") failed" << (msg.empty() ? "" : ": " + msg) << "\n";
    std::exit(1);
}
#define CHECK(c, ...) check_impl(static_cast<bool>(c), #c, __FILE__, __LINE__ __VA_OPT__(, ) __VA_ARGS__)

namespace fs = std::filesystem;

struct TempDir {
    fs::path path;
    TempDir() {
        std::string t = (fs::temp_directory_path() / "axt-XXXXXX").string();
        path = mkdtemp(t.data());
    }
    ~TempDir() {
        std::error_code ec;
        fs::remove_all(path, ec);
    }
    fs::path operator/(const char* p) const { return path / p; }
};

inline void write(const fs::path& p, std::string_view text) {
    fs::create_directories(p.parent_path());
    std::ofstream(p, std::ios::binary) << text;
}

/// Writes `text` with modification time `when` (unix seconds).
inline void write_at(const fs::path& p, std::string_view text, double when) {
    write(p, text);
    timeval tv[2];
    tv[0].tv_sec = tv[1].tv_sec = static_cast<time_t>(when);
    tv[0].tv_usec = tv[1].tv_usec = 0;
    utimes(p.c_str(), tv);
}

/// Unix time of a local date and hour.
inline double local(int y, int m, int d, int h) {
    tm t{};
    t.tm_year = y - 1900, t.tm_mon = m - 1, t.tm_mday = d, t.tm_hour = h, t.tm_isdst = -1;
    return static_cast<double>(mktime(&t));
}

inline void sleep_ms(int ms) {
    std::this_thread::sleep_for(std::chrono::milliseconds(ms));
}

/// The message of the exception `f` throws ("" when it does not throw).
template <class F>
std::string error_of(F f) {
    try {
        f();
    } catch (const std::exception& e) {
        return e.what();
    }
    return "";
}
