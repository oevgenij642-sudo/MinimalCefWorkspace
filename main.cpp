#include <iostream>
#include <vector>
#include <deque>
#include <string>
#include <sstream>
#include <fstream>
#include <filesystem>
#include <functional>
#include <memory>
#include <csignal>
#include <utility>
#include <mutex>
#include <thread>
#include <atomic>
#include <algorithm>
#include <cctype>
#include <cstdint>
#include <cstring>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <cmath>
#include <chrono>
#include <set>
#include <random>

#ifndef APP_VERSION
#define APP_VERSION "1.0.0"
#endif

#define STB_IMAGE_IMPLEMENTATION
#include "stb_image.h"

#define SDL_MAIN_HANDLED
#include <SDL.h>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#ifdef _MSC_VER
#pragma comment(linker, "/SUBSYSTEM:windows /ENTRY:mainCRTStartup")
#endif
using sock_t = SOCKET;
#define CLOSE_SOCK closesocket
#define INVALID_SOCK INVALID_SOCKET
#else
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/stat.h>
#include <netinet/in.h>
#include <unistd.h>
using sock_t = int;
#define CLOSE_SOCK close
#define INVALID_SOCK (-1)
#endif

#include "include/cef_version.h"
#include "include/cef_app.h"
#include "include/cef_client.h"
#include "include/cef_render_handler.h"
#include "include/cef_life_span_handler.h"
#include "include/cef_load_handler.h"
#include "include/cef_display_handler.h"
#include "include/cef_request_handler.h"
#include "include/cef_urlrequest.h"
#ifdef USE_MBEDTLS
#include "mbedtls/ssl.h"
#include "mbedtls/entropy.h"
#include "mbedtls/ctr_drbg.h"
#include "mbedtls/x509_crt.h"
#include "mbedtls/pk.h"
#include "mbedtls/ecp.h"
#include "mbedtls/bignum.h"
#include "mbedtls/error.h"
#include "mbedtls/net_sockets.h"
#endif
#include "include/wrapper/cef_helpers.h"

namespace fs = std::filesystem;

struct item_spec {
    std::string type;
    int x = 0, y = 0, w = 400, h = 300;
    std::string target;
    std::string schedule_mode = "always";
    std::string start_dt, end_dt;
    int refresh_sec = 0;
    int z = 0;
    bool hidden = false;
};

struct app_settings {
    int port = 8080;
    int width = 1360, height = 840;
    bool auto_size = false;
    std::string background = "background.png";
    std::string auth_user = "admin";
    std::string auth_pass = "admin123";
    bool software_render = false;
    std::string heartbeat_url;
    int heartbeat_sec = 60;
    std::string update_url;
    bool https_enabled = true;
    std::vector<item_spec> items;
};

struct update_status_info {
    std::string state = "idle";
    std::string latest_version;
    std::string download_url;
    std::string notes;
    std::string message = "Проверка не выполнялась";
};

std::mutex state_mtx;
app_settings global_cfg;
bool reload_requested = false;
bool prune_expired_requested = false;
bool heartbeat_now_requested = false;
bool update_check_requested = false;
bool update_install_requested = false;
bool update_apply_staged_requested = false;
std::string g_staged_update_path;
update_status_info g_upd;

int g_screen_w = 1360, g_screen_h = 840;
std::string g_hb_last_time;
std::string g_hb_last_status = "Не отправлялся";

std::atomic<bool> server_running{true};
std::atomic<bool> g_quit_requested{false};
std::atomic<bool> g_shutting_down{false};
std::atomic<bool> g_frame_dirty{true};
std::atomic<sock_t> g_srv_sock{INVALID_SOCK};

std::mutex auth_mtx;
std::set<std::string> active_sessions;

std::mutex log_mtx;
std::string g_base_dir;
uint64_t g_panel_gen = 0;
std::vector<CefRefPtr<CefURLRequest>> g_active_fetches;

std::string get_exe_path() {
#ifdef _WIN32
    char buf[MAX_PATH] = {};
    DWORD len = GetModuleFileNameA(nullptr, buf, MAX_PATH);
    return std::string(buf, len);
#else
    char buf[4096] = {};
    ssize_t len = readlink("/proc/self/exe", buf, sizeof(buf) - 1);
    return (len > 0) ? std::string(buf, static_cast<size_t>(len)) : "./MinimalCefWorkspace";
#endif
}

std::string get_exe_dir() {
    std::string p = get_exe_path();
    for (char& c : p) if (c == '\\') c = '/';
    size_t slash = p.find_last_of('/');
    return (slash == std::string::npos) ? "./" : p.substr(0, slash + 1);
}

std::string current_local_iso_minute() {
    std::time_t now = std::time(nullptr);
    std::tm tm_buf{};
#ifdef _WIN32
    localtime_s(&tm_buf, &now);
#else
    localtime_r(&now, &tm_buf);
#endif
    char buf[32];
    std::snprintf(buf, sizeof(buf), "%04d-%02d-%02dT%02d:%02d",
                  tm_buf.tm_year + 1900, tm_buf.tm_mon + 1, tm_buf.tm_mday,
                  tm_buf.tm_hour, tm_buf.tm_min);
    return buf;
}

std::string current_local_hms() {
    std::time_t now = std::time(nullptr);
    std::tm tm_buf{};
#ifdef _WIN32
    localtime_s(&tm_buf, &now);
#else
    localtime_r(&now, &tm_buf);
#endif
    char buf[32];
    std::snprintf(buf, sizeof(buf), "%02d.%02d.%04d %02d:%02d:%02d",
                  tm_buf.tm_mday, tm_buf.tm_mon + 1, tm_buf.tm_year + 1900,
                  tm_buf.tm_hour, tm_buf.tm_min, tm_buf.tm_sec);
    return buf;
}

void log_event(const char* level, const std::string& msg) {
    std::lock_guard<std::mutex> lock(log_mtx);
    std::string dir = g_base_dir.empty() ? "./" : g_base_dir;
    std::string path = dir + "panel.log";
    std::error_code ec;
    if (fs::exists(path, ec) && fs::file_size(path, ec) > 5u * 1024u * 1024u) {
        std::string old_path = dir + "panel.old.log";
        fs::remove(old_path, ec);
        fs::rename(path, old_path, ec);
    }
    std::ofstream out(path, std::ios::app);
    if (out.is_open()) {
        out << "[" << current_local_hms() << "] [" << level << "] " << msg << "\n";
        out.flush();
    }
}

std::string read_log_file(const std::string& base_dir, size_t max_tail_bytes) {
    std::lock_guard<std::mutex> lock(log_mtx);
    std::ifstream in(base_dir + "panel.log", std::ios::binary | std::ios::ate);
    if (!in.is_open()) return "";
    std::streamoff sz = in.tellg();
    if (sz <= 0) return "";
    std::streamoff start = 0;
    bool truncated = false;
    if (max_tail_bytes > 0 && static_cast<size_t>(sz) > max_tail_bytes) {
        start = sz - static_cast<std::streamoff>(max_tail_bytes);
        truncated = true;
    }
    in.seekg(start);
    std::string content(static_cast<size_t>(sz - start), '\0');
    in.read(content.data(), static_cast<std::streamsize>(content.size()));
    if (truncated) {
        size_t nl = content.find('\n');
        if (nl != std::string::npos) content = "... (показан хвост журнала) ...\n" + content.substr(nl + 1);
    }
    return content;
}

void clear_log_file(const std::string& base_dir) {
    {
        std::lock_guard<std::mutex> lock(log_mtx);
        std::ofstream out(base_dir + "panel.log", std::ios::trunc);
    }
    log_event("INFO", "Log cleared via web UI");
}

bool starts_with_icase(const std::string& str, const std::string& pref) {
    if (str.size() < pref.size()) return false;
    for (size_t i = 0; i < pref.size(); ++i)
        if (std::tolower(static_cast<unsigned char>(str[i])) != std::tolower(static_cast<unsigned char>(pref[i])))
            return false;
    return true;
}

bool ends_with_icase(const std::string& str, const std::string& suf) {
    if (str.size() < suf.size()) return false;
    size_t off = str.size() - suf.size();
    for (size_t i = 0; i < suf.size(); ++i)
        if (std::tolower(static_cast<unsigned char>(str[off + i])) != std::tolower(static_cast<unsigned char>(suf[i])))
            return false;
    return true;
}

std::string trim_str(const std::string& s) {
    size_t a = 0, b = s.size();
    while (a < b && std::isspace(static_cast<unsigned char>(s[a]))) ++a;
    while (b > a && std::isspace(static_cast<unsigned char>(s[b - 1]))) --b;
    return s.substr(a, b - a);
}

bool is_http_url(const std::string& s) {
    std::string t = trim_str(s);
    return starts_with_icase(t, "http://") || starts_with_icase(t, "https://");
}

std::string add_cache_buster(const std::string& url) {
    auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
    size_t hash_pos = url.find('#');
    std::string base = (hash_pos == std::string::npos) ? url : url.substr(0, hash_pos);
    std::string frag = (hash_pos == std::string::npos) ? "" : url.substr(hash_pos);
    char sep = (base.find('?') == std::string::npos) ? '?' : '&';
    return base + sep + "_cb=" + std::to_string(ms) + frag;
}

std::string extract_url_host(const std::string& url) {
    size_t pos = url.find("://");
    if (pos == std::string::npos) return "";
    size_t start = pos + 3;
    size_t at = url.find('@', start), slash = url.find_first_of("/?#", start);
    if (at != std::string::npos && (slash == std::string::npos || at < slash)) start = at + 1;
    size_t end = url.find_first_of(":/?#", start);
    std::string host = (end == std::string::npos) ? url.substr(start) : url.substr(start, end - start);
    std::transform(host.begin(), host.end(), host.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    if (host.rfind("www.", 0) == 0) host = host.substr(4);
    return host;
}

std::string escape_html_str(const std::string& s) {
    std::string out;
    out.reserve(s.size() + 16);
    for (char c : s) {
        if (c == '&') out += "&amp;";
        else if (c == '<') out += "&lt;";
        else if (c == '>') out += "&gt;";
        else if (c == '"') out += "&quot;";
        else out.push_back(c);
    }
    return out;
}

std::string make_data_html_url(const std::string& raw_html) {
    std::string enc;
    enc.reserve(raw_html.size() * 2);
    static const char* hex = "0123456789ABCDEF";
    for (unsigned char c : raw_html) {
        if (std::isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~') enc.push_back(static_cast<char>(c));
        else { enc.push_back('%'); enc.push_back(hex[(c >> 4) & 0xF]); enc.push_back(hex[c & 0xF]); }
    }
    return "data:text/html;charset=utf-8," + enc;
}

std::string generate_session_token() {
    static const char* hex = "0123456789abcdef";
    std::random_device rd;
    std::mt19937_64 gen(rd());
    std::uniform_int_distribution<uint64_t> dis;
    std::string tok;
    tok.reserve(32);
    for (int k = 0; k < 2; ++k) {
        uint64_t v = dis(gen);
        for (int i = 0; i < 16; ++i) tok.push_back(hex[(v >> (i * 4)) & 0xF]);
    }
    return tok;
}

std::string extract_session_cookie(const std::string& hdrs) {
    std::string low = hdrs;
    std::transform(low.begin(), low.end(), low.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    size_t pos = low.find("cookie:");
    if (pos == std::string::npos) return "";
    size_t line_end = hdrs.find("\r\n", pos);
    std::string line = hdrs.substr(pos + 7, line_end == std::string::npos ? std::string::npos : line_end - (pos + 7));
    size_t sid_pos = line.find("sid=");
    if (sid_pos == std::string::npos) return "";
    size_t val_start = sid_pos + 4;
    size_t val_end = line.find_first_of("; \r\n", val_start);
    return line.substr(val_start, val_end == std::string::npos ? std::string::npos : val_end - val_start);
}

bool is_request_authed(const std::string& hdrs) {
    {
        std::lock_guard<std::mutex> lock(state_mtx);
        if (global_cfg.auth_pass.empty()) return true;
    }
    std::string sid = extract_session_cookie(hdrs);
    if (sid.empty()) return false;
    std::lock_guard<std::mutex> lock(auth_mtx);
    return active_sessions.count(sid) > 0;
}

bool is_item_expired(const item_spec& it, const std::string& now_iso) {
    return it.schedule_mode == "range" && !it.end_dt.empty() && now_iso >= it.end_dt;
}

bool is_item_active(const item_spec& it, const std::string& now_iso) {
    if (it.hidden) return false;
    if (it.schedule_mode != "range") return true;
    if (!it.start_dt.empty() && now_iso < it.start_dt) return false;
    if (!it.end_dt.empty() && now_iso >= it.end_dt) return false;
    return true;
}

std::string escape_json(const std::string& s) {
    std::string res;
    for (char c : s) {
        if (c == '\\') res += "\\\\";
        else if (c == '"') res += "\\\"";
        else if (c == '\n') res += "\\n";
        else if (c != '\r') res += c;
    }
    return res;
}

std::vector<std::string> extract_all_json_strings(const std::string& json, const std::string& key) {
    std::vector<std::string> out;
    std::string needle = "\"" + key + "\"";
    size_t pos = 0;
    while ((pos = json.find(needle, pos)) != std::string::npos) {
        pos += needle.size();
        while (pos < json.size() && std::isspace(static_cast<unsigned char>(json[pos]))) ++pos;
        if (pos >= json.size() || json[pos] != ':') continue;
        ++pos;
        while (pos < json.size() && std::isspace(static_cast<unsigned char>(json[pos]))) ++pos;
        if (pos >= json.size() || json[pos] != '"') continue;
        ++pos;
        std::string val;
        while (pos < json.size()) {
            char c = json[pos++];
            if (c == '\\' && pos < json.size()) {
                char n = json[pos++];
                if (n == 'n') val.push_back('\n');
                else if (n == 'r') {}
                else if (n == 't') val.push_back('\t');
                else val.push_back(n);
            } else if (c == '"') {
                break;
            } else {
                val.push_back(c);
            }
        }
        out.push_back(val);
    }
    return out;
}

std::string extract_json_string(const std::string& json, const std::string& key) {
    auto v = extract_all_json_strings(json, key);
    return v.empty() ? "" : v.front();
}

bool parse_update_manifest(const std::string& json, std::string& out_ver, std::string& out_url, std::string& out_notes) {
    auto gh_urls = extract_all_json_strings(json, "browser_download_url");
    if (!gh_urls.empty()) {
        for (const auto& u : gh_urls) {
#ifdef _WIN32
            if (ends_with_icase(u, ".exe")) { out_url = u; break; }
#else
            if (!ends_with_icase(u, ".exe") && !ends_with_icase(u, ".zip")) { out_url = u; break; }
#endif
        }
        if (out_url.empty()) out_url = gh_urls.front();
        out_ver = extract_json_string(json, "tag_name");
        if (out_ver.empty()) out_ver = extract_json_string(json, "name");
        out_notes = extract_json_string(json, "body");
    } else {
        out_ver = extract_json_string(json, "version");
        out_url = extract_json_string(json, "url");
        out_notes = extract_json_string(json, "notes");
    }
    out_ver = trim_str(out_ver);
    out_url = trim_str(out_url);
    out_notes = trim_str(out_notes);
    if (out_notes.size() > 400) out_notes = out_notes.substr(0, 400) + "...";
    return !out_ver.empty() && is_http_url(out_url);
}

std::vector<int> parse_version_nums(std::string v) {
    v = trim_str(v);
    if (!v.empty() && (v[0] == 'v' || v[0] == 'V')) v = v.substr(1);
    std::vector<int> nums;
    size_t i = 0;
    while (i < v.size()) {
        if (std::isdigit(static_cast<unsigned char>(v[i]))) {
            int val = 0;
            while (i < v.size() && std::isdigit(static_cast<unsigned char>(v[i]))) {
                val = val * 10 + (v[i++] - '0');
            }
            nums.push_back(val);
        } else if (v[i] == '.') {
            ++i;
        } else {
            break;
        }
    }
    return nums;
}

bool is_newer_version(const std::string& cur_v, const std::string& rem_v) {
    auto a = parse_version_nums(cur_v);
    auto b = parse_version_nums(rem_v);
    if (!a.empty() && !b.empty()) {
        size_t n = std::max(a.size(), b.size());
        a.resize(n, 0);
        b.resize(n, 0);
        return b > a;
    }
    std::string ca = trim_str(cur_v), cb = trim_str(rem_v);
    if (!ca.empty() && (ca[0] == 'v' || ca[0] == 'V')) ca = ca.substr(1);
    if (!cb.empty() && (cb[0] == 'v' || cb[0] == 'V')) cb = cb.substr(1);
    return !cb.empty() && cb != ca;
}

bool is_valid_binary_payload(const unsigned char* data, size_t len) {
    if (!data || len < 65536) return false;
#ifdef _WIN32
    return data[0] == 'M' && data[1] == 'Z';
#else
    return data[0] == 0x7F && data[1] == 'E' && data[2] == 'L' && data[3] == 'F';
#endif
}

bool launch_self_updater(const std::string& base_dir, const std::string& staged_path) {
    std::string cur_exe = get_exe_path();
#ifdef _WIN32
    auto to_win = [](std::string s) {
        for (char& c : s) if (c == '/') c = '\\';
        return s;
    };
    std::string bat_path = base_dir + "apply_update.bat";
    std::string win_bat = to_win(bat_path);
    std::string win_exe = to_win(cur_exe);
    std::string win_new = to_win(staged_path);
    DWORD pid = GetCurrentProcessId();

    std::ofstream bat(bat_path, std::ios::trunc);
    if (!bat.is_open()) return false;
    bat << "@echo off\r\n"
        << "set \"PID=" << pid << "\"\r\n"
        << "set \"EXE=" << win_exe << "\"\r\n"
        << "set \"NEW=" << win_new << "\"\r\n"
        << "set \"BAK=" << win_exe << ".bak\"\r\n"
        << "set /a TRIES=0\r\n"
        << ":wait_loop\r\n"
        << "tasklist /FI \"PID eq %PID%\" 2>nul | find \"%PID%\" >nul\r\n"
        << "if not errorlevel 1 (\r\n"
        << "  set /a TRIES+=1\r\n"
        << "  if %TRIES% GEQ 25 goto force_kill\r\n"
        << "  ping -n 2 127.0.0.1 >nul\r\n"
        << "  goto wait_loop\r\n"
        << ")\r\n"
        << "goto do_swap\r\n"
        << ":force_kill\r\n"
        << "taskkill /F /PID %PID% >nul 2>&1\r\n"
        << "ping -n 2 127.0.0.1 >nul\r\n"
        << ":do_swap\r\n"
        << "if exist \"%BAK%\" del /f /q \"%BAK%\" >nul 2>&1\r\n"
        << "move /y \"%EXE%\" \"%BAK%\" >nul 2>&1\r\n"
        << "move /y \"%NEW%\" \"%EXE%\" >nul 2>&1\r\n"
        << "if not exist \"%EXE%\" (\r\n"
        << "  if exist \"%BAK%\" move /y \"%BAK%\" \"%EXE%\" >nul 2>&1\r\n"
        << ")\r\n"
        << "start \"\" \"%EXE%\"\r\n"
        << "del \"%~f0\" >nul 2>&1\r\n";
    bat.close();

    std::string cmd = "cmd.exe /c \"" + win_bat + "\"";
    std::vector<char> cmd_buf(cmd.begin(), cmd.end());
    cmd_buf.push_back('\0');
    STARTUPINFOA si{};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESHOWWINDOW;
    si.wShowWindow = SW_HIDE;
    PROCESS_INFORMATION pi{};
    if (!CreateProcessA(nullptr, cmd_buf.data(), nullptr, nullptr, FALSE,
                        CREATE_NO_WINDOW | DETACHED_PROCESS, nullptr, nullptr, &si, &pi)) {
        return false;
    }
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return true;
#else
    chmod(staged_path.c_str(), 0755);
    std::string sh_path = base_dir + "apply_update.sh";
    pid_t pid = getpid();
    std::ofstream sh(sh_path, std::ios::trunc);
    if (!sh.is_open()) return false;
    sh << "#!/bin/sh\n"
       << "PID=" << pid << "\n"
       << "i=0\n"
       << "while kill -0 \"$PID\" 2>/dev/null; do\n"
       << "  sleep 1\n"
       << "  i=$((i+1))\n"
       << "  [ \"$i\" -ge 20 ] && break\n"
       << "done\n"
       << "mv -f '" << cur_exe << "' '" << cur_exe << ".bak' 2>/dev/null || true\n"
       << "mv -f '" << staged_path << "' '" << cur_exe << "' || mv -f '" << cur_exe << ".bak' '" << cur_exe << "'\n"
       << "chmod +x '" << cur_exe << "'\n"
       << "nohup '" << cur_exe << "' >/dev/null 2>&1 &\n"
       << "rm -f \"$0\"\n";
    sh.close();
    chmod(sh_path.c_str(), 0755);
    std::string cmd = "nohup '" + sh_path + "' >/dev/null 2>&1 &";
    return std::system(cmd.c_str()) == 0;
#endif
}

std::string url_decode(const std::string& str) {
    std::string res;
    for (size_t i = 0; i < str.length(); ++i) {
        if (str[i] == '%' && i + 2 < str.length()) {
            int val = 0;
            std::istringstream is(str.substr(i + 1, 2));
            if (is >> std::hex >> val) { res += static_cast<char>(val); i += 2; }
            else res += str[i];
        } else if (str[i] == '+') res += ' ';
        else res += str[i];
    }
    return res;
}

std::string sanitize_filename(const std::string& base_dir, const std::string& raw) {
    std::string name = raw;
    size_t slash = name.find_last_of("/\\");
    if (slash != std::string::npos) name = name.substr(slash + 1);
    std::string ext, stem = name;
    size_t dot = name.find_last_of('.');
    if (dot != std::string::npos && dot > 0) {
        stem = name.substr(0, dot);
        for (char c : name.substr(dot))
            if (std::isalnum(static_cast<unsigned char>(c)) || c == '.')
                ext += static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    std::string clean;
    bool has_alnum = false;
    for (char c : stem) {
        if (std::isalnum(static_cast<unsigned char>(c))) { clean += c; has_alnum = true; }
        else if (c == '_' || c == '-') clean += c;
        else if (!clean.empty() && clean.back() != '_') clean += '_';
    }
    while (!clean.empty() && clean.front() == '_') clean.erase(clean.begin());
    while (!clean.empty() && clean.back() == '_') clean.pop_back();
    if (ext.empty()) ext = ".bin";
    if (!has_alnum || clean.empty()) {
        std::time_t now = std::time(nullptr);
        std::tm tm_buf{};
#ifdef _WIN32
        localtime_s(&tm_buf, &now);
#else
        localtime_r(&now, &tm_buf);
#endif
        char ts[32];
        std::snprintf(ts, sizeof(ts), "file_%04d%02d%02d_%02d%02d%02d",
                      tm_buf.tm_year + 1900, tm_buf.tm_mon + 1, tm_buf.tm_mday,
                      tm_buf.tm_hour, tm_buf.tm_min, tm_buf.tm_sec);
        clean = ts;
        std::error_code ec;
        std::string cand = clean + ext;
        int idx = 1;
        while (fs::exists(base_dir + "uploads/" + cand, ec) && idx < 1000)
            cand = clean + "_" + std::to_string(idx++) + ext;
        return cand;
    }
    return clean + ext;
}

std::string guess_mime(const std::string& p) {
    if (ends_with_icase(p, ".png")) return "image/png";
    if (ends_with_icase(p, ".jpg") || ends_with_icase(p, ".jpeg")) return "image/jpeg";
    if (ends_with_icase(p, ".bmp")) return "image/bmp";
    if (ends_with_icase(p, ".gif")) return "image/gif";
    if (ends_with_icase(p, ".webp")) return "image/webp";
    if (ends_with_icase(p, ".svg")) return "image/svg+xml";
    if (ends_with_icase(p, ".html") || ends_with_icase(p, ".htm")) return "text/html; charset=utf-8";
    if (ends_with_icase(p, ".css")) return "text/css; charset=utf-8";
    if (ends_with_icase(p, ".js")) return "application/javascript; charset=utf-8";
    return "application/octet-stream";
}

std::string guess_file_kind(const std::string& n) {
    if (ends_with_icase(n, ".png") || ends_with_icase(n, ".jpg") || ends_with_icase(n, ".jpeg") ||
        ends_with_icase(n, ".gif") || ends_with_icase(n, ".bmp") || ends_with_icase(n, ".webp") ||
        ends_with_icase(n, ".svg")) return "image";
    if (ends_with_icase(n, ".html") || ends_with_icase(n, ".htm")) return "file";
    return "other";
}

std::string resolve_path(const std::string& base_dir, const std::string& raw) {
    std::string p = trim_str(raw);
    for (char& c : p) if (c == '\\') c = '/';
    if (p.empty()) return base_dir;
    if (p[0] == '/' || (p.size() > 1 && p[1] == ':')) return p;
    return base_dir + p;
}

std::string format_cef_url(const std::string& base_dir, const std::string& type, const std::string& raw) {
    std::string val = trim_str(raw);
    for (char& c : val) if (c == '\\') c = '/';
    if (type == "file") {
        if (starts_with_icase(val, "file://")) return val;
        std::string full = resolve_path(base_dir, val);
        return (!full.empty() && full[0] == '/') ? ("file://" + full) : ("file:///" + full);
    }
    if (starts_with_icase(val, "file://") || starts_with_icase(val, "https://")) return val;
    if (starts_with_icase(val, "http://")) return "https://" + val.substr(7);
    return "https://" + val;
}

void save_config(const std::string& base_dir, const app_settings& cfg) {
    std::ofstream out(base_dir + "config.ini", std::ios::trunc);
    out << "port=" << cfg.port << "\nwidth=" << cfg.width << "\nheight=" << cfg.height
        << "\nauto_size=" << (cfg.auto_size ? 1 : 0) << "\nbackground=" << cfg.background
        << "\nauth_user=" << cfg.auth_user << "\nauth_pass=" << cfg.auth_pass
        << "\nsoftware_render=" << (cfg.software_render ? 1 : 0)
        << "\nheartbeat_url=" << cfg.heartbeat_url << "\nheartbeat_sec=" << cfg.heartbeat_sec
        << "\nupdate_url=" << cfg.update_url
        << "\nhttps_enabled=" << (cfg.https_enabled ? 1 : 0) << "\n";
    for (const auto& it : cfg.items) {
        out << "item=" << it.type << "|" << it.x << "|" << it.y << "|" << it.w << "|" << it.h
            << "|" << it.target << "|" << (it.schedule_mode.empty() ? "always" : it.schedule_mode)
            << "|" << it.start_dt << "|" << it.end_dt << "|" << it.refresh_sec
            << "|" << it.z << "|" << (it.hidden ? 1 : 0) << "\n";
    }
    out.flush();
}

bool sweep_expired_locked(const std::string& base_dir) {
    std::string now_iso = current_local_iso_minute();
    bool changed = false;
    for (auto& it : global_cfg.items) {
        if (!it.hidden && is_item_expired(it, now_iso)) { it.hidden = true; changed = true; }
    }
    if (changed) { save_config(base_dir, global_cfg); prune_expired_requested = true; }
    return changed;
}

app_settings load_config(const std::string& base_dir) {
    app_settings cfg;
    std::ifstream in(base_dir + "config.ini");
    if (!in.is_open()) {
        cfg.items = {
            {"url",   20,  20, 650, 390, "https://www.google.com",    "always", "", "", 0, 0, false},
            {"file",  690, 20, 650, 390, "demo_local.html",           "always", "", "", 0, 1, false},
            {"image", 20, 430, 650, 390, "background.png",            "always", "", "", 0, 2, false},
            {"url",   690, 430, 650, 390, "https://www.wikipedia.org", "always", "", "", 0, 3, false}
        };
        save_config(base_dir, cfg);
        log_event("INFO", "Created default config.ini");
        return cfg;
    }
    std::string line;
    while (std::getline(in, line)) {
        while (!line.empty() && (line.back() == '\r' || line.back() == '\n')) line.pop_back();
        if (line.empty() || line[0] == '#' || line[0] == ';') continue;
        size_t eq = line.find('=');
        if (eq == std::string::npos) continue;
        std::string key = line.substr(0, eq), val = line.substr(eq + 1);
        if (key == "port") cfg.port = std::clamp(std::atoi(val.c_str()), 1024, 65535);
        else if (key == "width") cfg.width = std::max(640, std::atoi(val.c_str()));
        else if (key == "height") cfg.height = std::max(480, std::atoi(val.c_str()));
        else if (key == "auto_size") cfg.auto_size = (std::atoi(val.c_str()) != 0);
        else if (key == "background") cfg.background = val;
        else if (key == "auth_user") cfg.auth_user = val;
        else if (key == "auth_pass") cfg.auth_pass = val;
        else if (key == "software_render") cfg.software_render = (std::atoi(val.c_str()) != 0);
        else if (key == "heartbeat_url") cfg.heartbeat_url = trim_str(val);
        else if (key == "heartbeat_sec") cfg.heartbeat_sec = std::clamp(std::atoi(val.c_str()), 0, 86400);
        else if (key == "update_url") cfg.update_url = trim_str(val);
        else if (key == "https_enabled") cfg.https_enabled = (std::atoi(val.c_str()) != 0);
        else if (key == "item") {
            std::vector<std::string> pts;
            for (size_t start = 0;;) {
                size_t pos = val.find('|', start);
                if (pos == std::string::npos) { pts.push_back(val.substr(start)); break; }
                pts.push_back(val.substr(start, pos - start));
                start = pos + 1;
            }
            if (pts.size() >= 6) {
                item_spec it;
                it.type = pts[0];
                it.x = std::atoi(pts[1].c_str()); it.y = std::atoi(pts[2].c_str());
                it.w = std::max(16, std::atoi(pts[3].c_str())); it.h = std::max(16, std::atoi(pts[4].c_str()));
                it.target = pts[5];
                if (pts.size() >= 7 && !pts[6].empty()) it.schedule_mode = pts[6];
                if (pts.size() >= 8) it.start_dt = pts[7];
                if (pts.size() >= 9) it.end_dt = pts[8];
                if (pts.size() >= 10) it.refresh_sec = std::max(0, std::atoi(pts[9].c_str()));
                if (pts.size() >= 11) it.z = std::atoi(pts[10].c_str());
                if (pts.size() >= 12) it.hidden = (std::atoi(pts[11].c_str()) != 0);
                cfg.items.push_back(it);
            }
        }
    }
    return cfg;
}

std::string serialize_state_json(const app_settings& cfg) {
    std::ostringstream ss;
    ss << "{\"version\":\"" << escape_json(APP_VERSION) << "\""
       << ",\"width\":" << cfg.width << ",\"height\":" << cfg.height
       << ",\"auto_size\":" << (cfg.auto_size ? "true" : "false")
       << ",\"screen_w\":" << g_screen_w << ",\"screen_h\":" << g_screen_h
       << ",\"background\":\"" << escape_json(cfg.background) << "\""
       << ",\"heartbeat_url\":\"" << escape_json(cfg.heartbeat_url) << "\""
       << ",\"heartbeat_sec\":" << cfg.heartbeat_sec
       << ",\"hb_time\":\"" << escape_json(g_hb_last_time) << "\""
       << ",\"hb_status\":\"" << escape_json(g_hb_last_status) << "\""
       << ",\"update_url\":\"" << escape_json(cfg.update_url) << "\",\"items\":[";
    for (size_t i = 0; i < cfg.items.size(); ++i) {
        const auto& it = cfg.items[i];
        ss << "{\"type\":\"" << escape_json(it.type) << "\",\"x\":" << it.x << ",\"y\":" << it.y
           << ",\"w\":" << it.w << ",\"h\":" << it.h << ",\"target\":\"" << escape_json(it.target)
           << "\",\"schedule_mode\":\"" << escape_json(it.schedule_mode)
           << "\",\"start_dt\":\"" << escape_json(it.start_dt)
           << "\",\"end_dt\":\"" << escape_json(it.end_dt)
           << "\",\"refresh_sec\":" << it.refresh_sec << ",\"z\":" << it.z
           << ",\"hidden\":" << (it.hidden ? "true" : "false") << "}";
        if (i + 1 < cfg.items.size()) ss << ",";
    }
    ss << "]}";
    return ss.str();
}

std::string serialize_update_status_json() {
    std::ostringstream ss;
    ss << "{\"current_version\":\"" << escape_json(APP_VERSION) << "\""
       << ",\"update_url\":\"" << escape_json(global_cfg.update_url) << "\""
       << ",\"state\":\"" << escape_json(g_upd.state) << "\""
       << ",\"latest_version\":\"" << escape_json(g_upd.latest_version) << "\""
       << ",\"download_url\":\"" << escape_json(g_upd.download_url) << "\""
       << ",\"notes\":\"" << escape_json(g_upd.notes) << "\""
       << ",\"message\":\"" << escape_json(g_upd.message) << "\"}";
    return ss.str();
}

std::string serialize_files_json(const std::string& base_dir) {
    struct file_info { std::string name, path, kind; uintmax_t size; int w, h; };
    std::vector<file_info> list;
    std::error_code ec;
    fs::path dir = fs::path(base_dir) / "uploads";
    if (fs::exists(dir, ec) && fs::is_directory(dir, ec)) {
        for (const auto& entry : fs::directory_iterator(dir, ec)) {
            if (ec || !entry.is_regular_file(ec)) continue;
            std::string fname = entry.path().filename().string();
            uintmax_t fsz = entry.file_size(ec); if (ec) fsz = 0;
            std::string kind = guess_file_kind(fname);
            int iw = 0, ih = 0, ic = 0;
            if (kind == "image" && !stbi_info(entry.path().string().c_str(), &iw, &ih, &ic)) { iw = ih = 0; }
            list.push_back({fname, "uploads/" + fname, kind, fsz, iw, ih});
        }
    }
    std::sort(list.begin(), list.end(), [](const file_info& a, const file_info& b) { return a.name < b.name; });
    std::ostringstream ss;
    ss << "[";
    for (size_t i = 0; i < list.size(); ++i) {
        ss << "{\"name\":\"" << escape_json(list[i].name) << "\",\"path\":\"" << escape_json(list[i].path)
           << "\",\"kind\":\"" << list[i].kind << "\",\"size\":" << list[i].size
           << ",\"w\":" << list[i].w << ",\"h\":" << list[i].h << "}";
        if (i + 1 < list.size()) ss << ",";
    }
    ss << "]";
    return ss.str();
}

std::string get_admin_html() {
    std::string html;
    html.reserve(44000);

    html += R"html(<!DOCTYPE html><html lang="ru"><head><meta charset="utf-8"><title>Управление панелью</title><style>
*{box-sizing:border-box}
html,body{margin:0;padding:0;width:100vw;height:100vh;overflow:hidden;background:#0e1013;color:#e4e4e4;font-family:Tahoma,Arial,sans-serif;font-size:13px}
#stage{position:relative;width:100vw;height:100vh;z-index:1;isolation:isolate;background-color:#242830;background-size:100% 100%;background-position:center;overflow:hidden;user-select:none}
.toolbar{position:fixed;top:10px;right:12px;z-index:100;display:flex;gap:6px;align-items:center;flex-wrap:wrap;background:rgba(24,27,32,.9);border:1px solid #444b57;padding:6px 10px;border-radius:6px;backdrop-filter:blur(6px);box-shadow:0 4px 16px rgba(0,0,0,.5)}
button{padding:5px 10px;background:#353b45;color:#fff;border:1px solid #5a6270;border-radius:3px;cursor:pointer;font-size:12px}
button:hover{background:#454d59}button:disabled{opacity:.5;cursor:default}
button.primary{background:#2d6da3;border-color:#4b8ec7;font-weight:bold}button.primary:hover{background:#377db8}
button.primary.dirty{background:#2c8a4b;border-color:#52c979}button.primary.dirty:hover{background:#34a158}
button.warn{background:#b87a14;border-color:#e09c2b;font-weight:bold}button.warn:hover{background:#cc8918}
button.danger{background:#8a2c2c;border-color:#b84242}button.danger:hover{background:#a83535}
button.sm{padding:3px 7px;font-size:11px}
.edit-only,.auth-only{display:none}.authed .auth-only{display:inline-block}.editing .edit-only{display:inline-block}
#status{font-size:12px;color:#7cd992;margin-right:4px}
.blk{position:absolute;overflow:hidden}.blk.sched-off{opacity:.35}body:not(.editing) .blk.sched-off{display:none}
.blk iframe,.blk img{width:100%;height:100%;border:0;display:block;object-fit:fill}
.edit-ph{position:absolute;inset:0;display:flex;flex-direction:column;align-items:center;justify-content:center;gap:6px;padding:12px;text-align:center;background:rgba(20,25,34,.88);color:#dce4f0;border:1px solid #3c4657}
.edit-ph .ph-ico{font-size:26px;line-height:1}
.edit-ph .ph-url{font-family:Consolas,monospace;font-size:12px;color:#8ec5ff;word-break:break-all;max-width:94%;overflow:hidden;display:-webkit-box;-webkit-line-clamp:3;-webkit-box-orient:vertical}
.edit-ph .ph-meta{font-size:11px;color:#9aa6b8}
body.dragging iframe{pointer-events:none}
.blk .overlay{display:none;pointer-events:none;position:absolute;inset:0;z-index:5;border:2px dashed #5aa2e0;background:rgba(20,30,45,.14);cursor:move}
.editing .blk .overlay{display:block;pointer-events:auto}
.editing .blk:hover .overlay{border-color:#f0b429;background:rgba(240,180,41,.16)}
.editing .blk.selected .overlay{border:3px solid #f0b429;background:rgba(240,180,41,.18);box-shadow:inset 0 0 0 1px rgba(255,255,255,.35)}
.blk .rsz{display:none;position:absolute;right:0;bottom:0;width:14px;height:14px;background:#f0b429;cursor:nwse-resize;z-index:6}
.editing .blk .rsz{display:block}
#hotkey-bar{display:none;position:fixed;bottom:10px;left:12px;z-index:90;background:rgba(20,24,30,.88);border:1px solid #444b57;border-radius:5px;padding:5px 10px;font-size:11px;color:#b8c4d4;backdrop-filter:blur(4px);pointer-events:none}
.editing #hotkey-bar{display:block}
#hotkey-bar b{color:#f0b429;font-family:Consolas,monospace}
)html";

    html += R"html(
#lib-drawer{display:none;position:fixed;top:0;left:0;bottom:0;width:340px;max-width:90vw;z-index:150;background:rgba(22,26,32,.96);border-right:1px solid #444b57;box-shadow:6px 0 24px rgba(0,0,0,.65);backdrop-filter:blur(6px);flex-direction:column;padding:12px;gap:10px;user-select:none}
#lib-drawer.open{display:flex}
.drawer-hdr{display:flex;justify-content:space-between;align-items:center;border-bottom:1px solid #353b45;padding-bottom:8px;font-weight:bold}
.lib-quick,.tabs{display:flex;gap:6px}.lib-quick button,.tab-btn{flex:1}
.tab-btn{background:#262b33;border-color:#444b57;text-align:center}.tab-btn.active{background:#2d6da3;border-color:#4b8ec7;font-weight:bold}
.drop-zone{border:2px dashed #4f647d;border-radius:5px;padding:10px;text-align:center;background:#14181f;color:#b8c6d8;font-size:12px;cursor:pointer}
.drop-zone:hover,.drop-zone.over{border-color:#f0b429;background:#1e2530;color:#fff}
.lib-hint{font-size:11px;color:#8f99a8}
.lib-list{display:flex;flex-direction:column;gap:7px;flex:1;overflow-y:auto;padding-right:2px}
.lib-row{display:flex;align-items:center;justify-content:space-between;gap:8px;background:#14171c;border:1px solid #323842;border-radius:4px;padding:7px 8px}
.lib-row.draggable{cursor:grab}.lib-row.draggable:hover{border-color:#5aa2e0;background:#1a2029}.lib-row.draggable:active{cursor:grabbing}
.lib-info{display:flex;align-items:center;gap:8px;min-width:0;flex:1}
.lib-thumb{width:46px;height:34px;object-fit:cover;border-radius:2px;border:1px solid #3a414d;background:#0e1013;flex-shrink:0;display:flex;align-items:center;justify-content:center;font-size:17px;pointer-events:none}
.lib-meta{min-width:0;flex:1}
.lib-title{font-family:Consolas,monospace;font-size:12px;color:#fff;overflow:hidden;text-overflow:ellipsis;white-space:nowrap}
.lib-sub{font-size:11px;color:#9aa3b2;margin-top:3px;display:flex;gap:5px;flex-wrap:wrap;align-items:center}
.badge{display:inline-block;padding:1px 5px;border-radius:3px;font-size:10px;font-weight:bold;background:#2e3642;color:#d6deeb}
.badge.exp{background:#733128;color:#ffd4cc}.badge.hid{background:#5c4918;color:#ffe4a3}.badge.ok{background:#1e5232;color:#baf2ce}
.lib-acts{display:flex;gap:4px;flex-shrink:0}.empty-note{color:#8c95a3;text-align:center;padding:24px 8px;font-size:12px}
#drag-ghost{display:none;position:fixed;z-index:400;pointer-events:none;background:rgba(29,36,46,.94);border:2px solid #f0b429;border-radius:5px;padding:6px 10px;box-shadow:0 8px 24px rgba(0,0,0,.7);color:#fff;font-size:12px;align-items:center;gap:8px;max-width:260px}
#drag-ghost.active{display:flex}#drag-ghost img{width:38px;height:28px;object-fit:cover;border-radius:2px}
.modal-bg,#cal-bg{display:none;position:fixed;inset:0;background:rgba(0,0,0,.65);align-items:center;justify-content:center}
.modal-bg{z-index:200}#cal-bg{z-index:300;background:rgba(0,0,0,.55)}
.modal-bg.open,#cal-bg.open{display:flex}
.modal{width:490px;max-width:94vw;max-height:88vh;overflow-y:auto;background:#1e2228;border:1px solid #48505e;border-radius:6px;padding:14px 16px;display:flex;flex-direction:column;gap:10px;box-shadow:0 8px 28px rgba(0,0,0,.7)}
.modal.wide{width:760px}
.modal-hdr{display:flex;justify-content:space-between;align-items:center;border-bottom:1px solid #353b45;padding-bottom:8px;font-weight:bold}
.row{display:flex;gap:8px;align-items:center}.row label{width:118px;color:#bbb;font-size:12px;flex-shrink:0}
input[type="text"],input[type="password"],input[type="number"],select{flex:1;padding:5px 7px;background:#121418;color:#fff;border:1px solid #4d5563;border-radius:2px;font-family:Consolas,monospace;font-size:12px;min-width:0}
input:disabled{opacity:.55}.num{width:72px;flex:none!important}.dt-inp{cursor:pointer}
.modal-foot{display:flex;justify-content:space-between;align-items:center;gap:8px;margin-top:6px;border-top:1px solid #353b45;padding-top:10px}
.foot-grp{display:flex;gap:6px;align-items:center}
.hint-box{background:#14181f;border:1px solid #313844;border-radius:4px;padding:8px 10px;font-size:11px;color:#9aa6b8;line-height:1.45}
.err{color:#ff6b6b;font-size:12px;min-height:16px}
.cal-box{width:300px;background:#1b1f25;border:1px solid #556070;border-radius:6px;padding:12px;box-shadow:0 10px 30px rgba(0,0,0,.8);display:flex;flex-direction:column;gap:10px}
.cal-top{display:flex;justify-content:space-between;align-items:center;font-weight:bold}
.cal-grid{display:grid;grid-template-columns:repeat(7,1fr);gap:3px;text-align:center}
.cal-dow{font-size:11px;color:#8d97a6;padding:4px 0}
.cal-day{padding:6px 0;border-radius:3px;cursor:pointer;font-size:12px;background:#252a33;border:1px solid transparent;color:#e4e4e4}
.cal-day:hover{background:#363e4b;border-color:#5a6678}.cal-day.today{border-color:#f0b429}.cal-day.sel{background:#2d6da3;color:#fff;font-weight:bold;border-color:#63aef0}
.cal-time{display:flex;gap:6px;align-items:center;justify-content:center}.cal-time select{flex:none;width:68px;text-align:center}
.cal-foot{display:flex;justify-content:space-between;gap:6px;padding-top:6px;border-top:1px solid #353b45}
</style></head><body>
<div class="toolbar">
  <span id="status"></span>
  <button class="edit-only" onclick="toggle_library()">Библиотека<span id="lib-cnt"></span></button>
  <button class="edit-only" onclick="open_screen_modal()">Фон / Экран</button>
  <button class="edit-only" onclick="open_settings_modal()">Настройки</button>
  <button id="save-btn" class="primary edit-only" onclick="apply_state()">Сохранить</button>
  <button id="toggle-btn" class="warn" onclick="on_edit_click()">Редактировать</button>
  <button class="danger auth-only" onclick="reboot_pc()">Перезагрузить ПК</button>
  <button class="auth-only" onclick="do_logout()">Выйти</button>
</div>
<div id="hotkey-bar"></div>
<input type="file" id="global-upload" multiple accept="image/*,.html,.htm" style="display:none">
<div id="lib-drawer"></div><div id="drag-ghost"></div><div id="stage"></div>
<div id="modal-bg" class="modal-bg" onclick="if(event.target===this) close_modal()"><div class="modal" id="modal-box"></div></div>
<div id="cal-bg" onclick="if(event.target===this) close_calendar()"><div class="cal-box" id="cal-box"></div></div>
)html";

    html += R"html(<script>
let state={version:'1.0.0',width:1360,height:840,auto_size:false,screen_w:1360,screen_h:840,background:'background.png',heartbeat_url:'',heartbeat_sec:60,hb_time:'',hb_status:'',update_url:'',items:[]};
let saved_screen_snap={width:1360,height:840,auto_size:false,background:'background.png'};
let edit_mode=false,is_authed=false,auth_user='admin',auth_enabled=true,server_files=[],lib_open=false,lib_tab='files',has_unsaved=false;
let selected_idx=-1,modal_item_idx=-1,view_refresh_ts={},upd_poll_timer=null;
const MONTHS_RU=['Январь','Февраль','Март','Апрель','Май','Июнь','Июль','Август','Сентябрь','Октябрь','Ноябрь','Декабрь'];
const sx=()=>window.innerWidth/state.width, sy=()=>window.innerHeight/state.height;
function set_dirty(f){has_unsaved=!!f;const b=document.getElementById('save-btn');if(!b)return;b.classList.toggle('dirty',has_unsaved);b.textContent=has_unsaved?'Сохранить *':'Сохранить';}
function esc_html(s){return String(s||'').replace(/&/g,'&amp;').replace(/</g,'&lt;').replace(/>/g,'&gt;').replace(/"/g,'&quot;');}
function media_url(p,cb){
  if(!p)return '';
  const t=String(p).trim();
  let u=/^https?:\/\//i.test(t)?t:'/media/'+encodeURIComponent(t).replace(/%2F/g,'/');
  if(cb){const hi=u.indexOf('#'),base=hi<0?u:u.slice(0,hi),frag=hi<0?'':u.slice(hi);u=base+(base.includes('?')?'&':'?')+'_cb='+Date.now()+frag;}
  return u;
}
function now_iso_minute(){const d=new Date(),p=n=>String(n).padStart(2,'0');return `${d.getFullYear()}-${p(d.getMonth()+1)}-${p(d.getDate())}T${p(d.getHours())}:${p(d.getMinutes())}`;}
function fmt_dt_ru(iso){const m=(iso||'').match(/^(\d{4})-(\d{2})-(\d{2})T(\d{2}):(\d{2})/);return m?`${m[3]}.${m[2]}.${m[1]} ${m[4]}:${m[5]}`:(iso||'');}
function fmt_size(b){return b<1024?b+' Б':(b<1048576?(b/1024).toFixed(1)+' КБ':(b/1048576).toFixed(2)+' МБ');}
function is_expired(it){return it.schedule_mode==='range'&&!!it.end_dt&&now_iso_minute()>=it.end_dt;}
function is_active(it){if(it.hidden)return false;if(it.schedule_mode!=='range')return true;const n=now_iso_minute();return (!it.start_dt||n>=it.start_dt)&&(!it.end_dt||n<it.end_dt);}
function show_status(m){const s=document.getElementById('status');s.textContent=m;setTimeout(()=>{if(s.textContent===m)s.textContent='';},2500);}
function update_lib_badge(){const c=state.items.filter(x=>x.hidden).length,e=document.getElementById('lib-cnt');if(e)e.textContent=c>0?` (${c})`:'';}
function update_hotkey_bar(){
  const bar=document.getElementById('hotkey-bar');if(!bar)return;
  if(selected_idx>=0&&state.items[selected_idx]&&!state.items[selected_idx].hidden){
    bar.innerHTML=`Выбран <b>#${selected_idx+1}</b> · <b>Del</b>: удалить с сервера · <b>Shift+Del</b>: скрыть · <b>Enter</b>: свойства · <b>←↑↓→</b>: сдвиг (+Shift ×10) · <b>[ / ]</b>: слой · <b>Ctrl+S</b>: сохранить`;
  }else{
    bar.innerHTML=`Клик по блоку — выбрать · <b>Ctrl+V</b>: вставить картинку из буфера · <b>Ctrl+S</b>: сохранить · <b>Esc</b>: закрыть`;
  }
}
function select_item(idx){
  selected_idx=(idx>=0&&state.items[idx]&&!state.items[idx].hidden)?idx:-1;
  document.querySelectorAll('.blk.selected').forEach(el=>el.classList.remove('selected'));
  if(selected_idx>=0){const el=document.getElementById('blk-'+selected_idx);if(el)el.classList.add('selected');}
  update_hotkey_bar();
}
function sync_auth_ui(){document.body.classList.toggle('authed',is_authed);if(!is_authed&&edit_mode){edit_mode=false;selected_idx=-1;document.body.classList.remove('editing');document.getElementById('toggle-btn').textContent='Редактировать';close_library();close_modal();render_stage();}}
async function check_auth(){const r=await fetch('/api/auth');if(r.ok){const d=await r.json();is_authed=!!d.authenticated;if(d.user!==undefined)auth_user=d.user;if(d.auth_enabled!==undefined)auth_enabled=!!d.auth_enabled;sync_auth_ui();}}
function on_edit_click(){if(!is_authed){open_login_modal();return;}edit_mode=!edit_mode;document.body.classList.toggle('editing',edit_mode);document.getElementById('toggle-btn').textContent=edit_mode?'Готово':'Редактировать';if(!edit_mode){selected_idx=-1;close_library();close_modal();}render_stage();update_hotkey_bar();}
function open_login_modal(){
  document.getElementById('modal-box').classList.remove('wide');
  document.getElementById('modal-box').innerHTML=`<div class="modal-hdr"><span>Авторизация администратора</span><button onclick="close_modal()">✕</button></div>
    <form onsubmit="event.preventDefault();submit_login();" style="display:flex;flex-direction:column;gap:10px;">
      <div class="row"><label>Логин:</label><input type="text" id="l-user" placeholder="Логин" autocomplete="username"></div>
      <div class="row"><label>Пароль:</label><input type="password" id="l-pass" autocomplete="current-password"></div>
      <div class="err" id="l-err"></div>
      <div class="modal-foot"><button type="button" onclick="close_modal()">Отмена</button><button type="submit" class="primary">Войти</button></div>
    </form>`;
  document.getElementById('modal-bg').classList.add('open');
  setTimeout(()=>{const e=document.getElementById('l-user');if(e)e.focus();},30);
}
async function submit_login(){
  const r=await fetch('/api/login',{method:'POST',body:'user='+encodeURIComponent(document.getElementById('l-user').value)+'\npass='+encodeURIComponent(document.getElementById('l-pass').value)});
  if(r.ok){await check_auth();close_modal();edit_mode=true;document.body.classList.add('editing');document.getElementById('toggle-btn').textContent='Готово';render_stage();update_hotkey_bar();show_status('Вход выполнен');}
  else document.getElementById('l-err').textContent='Неверный логин или пароль';
}
async function do_logout(){await fetch('/api/logout',{method:'POST'});is_authed=false;sync_auth_ui();show_status('Вы вышли из системы');}
async function load_state(){const r=await fetch('/api/state');state=await r.json();saved_screen_snap={width:state.width,height:state.height,auto_size:!!state.auto_size,background:state.background};set_dirty(false);render_stage();}
async function fetch_server_files(){const r=await fetch('/api/files');if(r.status===401){is_authed=false;sync_auth_ui();return [];}if(r.ok){server_files=await r.json();return server_files;}return [];}
function fit_natural_size(nw,nh){let w=Math.max(16,Math.round(nw||420)),h=Math.max(16,Math.round(nh||300));if(w>state.width||h>state.height){const k=Math.min(state.width/w,state.height/h);w=Math.max(16,Math.round(w*k));h=Math.max(16,Math.round(h*k));}return{w,h};}
function get_image_dims(rel,kw,kh){return new Promise(res=>{if(kw>0&&kh>0){res(fit_natural_size(kw,kh));return;}const img=new Image();img.onload=()=>res(fit_natural_size(img.naturalWidth,img.naturalHeight));img.onerror=()=>res({w:420,h:300});img.src=media_url(rel,true);});}
)html";

    html += R"html(
async function upload_single_file(file){const r=await fetch('/api/upload?name='+encodeURIComponent(file.name),{method:'POST',body:file});if(r.status===401){is_authed=false;sync_auth_ui();open_login_modal();return null;}return r.ok?(await r.json()).path:null;}
async function upload_to_library(fl){const arr=Array.from(fl||[]);if(!arr.length)return;show_status('Загрузка...');let ok=0;for(const f of arr)if(await upload_single_file(f))ok++;if(ok>0){show_status(ok===1?'Файл загружен в Библиотеку':`Загружено файлов: ${ok}`);await open_library('files');}else show_status('Ошибка загрузки');}
function trigger_upload(){const i=document.getElementById('global-upload');i.value='';i.click();}
document.getElementById('global-upload').onchange=e=>upload_to_library(e.target.files);
async function handle_pasted_image(blob){
  if(!blob)return;
  const raw_ext=(blob.type&&blob.type.includes('/'))?blob.type.split('/')[1].replace(/[^a-z0-9]/gi,''):'png';
  const ext=raw_ext==='jpeg'?'jpg':(raw_ext||'png');
  const d=new Date(),p=n=>String(n).padStart(2,'0');
  const fname=`paste_${d.getFullYear()}${p(d.getMonth()+1)}${p(d.getDate())}_${p(d.getHours())}${p(d.getMinutes())}${p(d.getSeconds())}.${ext}`;
  const named=new File([blob],fname,{type:blob.type||'image/png'});
  show_status('Загрузка из буфера...');
  const path=await upload_single_file(named);
  if(!path){show_status('Ошибка загрузки');return;}
  if(modal_item_idx>=0&&state.items[modal_item_idx]&&state.items[modal_item_idx].type==='image'){
    const i=modal_item_idx,it=state.items[i];it.target=path;
    const mt=document.getElementById('m-target');if(mt)mt.value=path;
    const dm=await get_image_dims(path,0,0);it.w=dm.w;it.h=dm.h;
    const mw=document.getElementById('m-w'),mh=document.getElementById('m-h');if(mw)mw.value=dm.w;if(mh)mh.value=dm.h;
    render_stage();set_dirty(true);show_status('Картинка вставлена из буфера');
  }else if(document.getElementById('m-bg')){
    state.background=path;document.getElementById('m-bg').value=path;
    document.getElementById('stage').style.backgroundImage=`url('${media_url(path,true)}')`;
    set_dirty(true);show_status('Фон вставлен из буфера');
  }else{
    const dm=await get_image_dims(path,0,0),mz=state.items.reduce((m,x)=>Math.max(m,x.z||0),0);
    state.items.push({type:'image',x:Math.max(0,Math.round((state.width-dm.w)/2)),y:Math.max(0,Math.round((state.height-dm.h)/2)),w:dm.w,h:dm.h,target:path,schedule_mode:'always',start_dt:'',end_dt:'',refresh_sec:0,z:mz+1,hidden:false});
    selected_idx=state.items.length-1;render_stage();
    if(lib_open){await fetch_server_files();render_library();}
    set_dirty(true);show_status('Картинка вставлена из буфера (нажмите «Сохранить»)');
  }
}
async function paste_from_clipboard_btn(){
  if(navigator.clipboard&&navigator.clipboard.read){
    try{
      const items=await navigator.clipboard.read();
      for(const ci of items){
        const imgType=ci.types.find(t=>t.startsWith('image/'));
        if(imgType){await handle_pasted_image(await ci.getType(imgType));return;}
      }
      show_status('В буфере обмена нет картинки');return;
    }catch(e){}
  }
  show_status('Нажмите Ctrl+V на клавиатуре для вставки картинки');
}
function add_item(type){const def=type==='url'?'https://example.com':(type==='file'?'demo_local.html':'');const mz=state.items.reduce((m,x)=>Math.max(m,x.z||0),0);state.items.push({type,x:60,y:60,w:420,h:300,target:def,schedule_mode:'always',start_dt:'',end_dt:'',refresh_sec:0,z:mz+1,hidden:false});selected_idx=state.items.length-1;render_stage();set_dirty(true);open_item_modal(selected_idx);}
async function delete_file_api(rel){if(!rel||!rel.startsWith('uploads/'))return;const r=await fetch('/api/delete_file',{method:'POST',body:'path='+encodeURIComponent(rel)});if(r.status===401){is_authed=false;sync_auth_ui();open_login_modal();}}
function hide_item(i){const it=state.items[i];if(!it)return;it.hidden=true;if(selected_idx===i)selected_idx=-1;close_modal();render_stage();if(lib_open)render_library();set_dirty(true);show_status('Скрыто (нажмите «Сохранить»)');}
async function delete_item(i){
  const it=state.items[i];if(!it)return;
  const tgt=it.target;state.items.splice(i,1);selected_idx=-1;
  if(tgt&&tgt.startsWith('uploads/')){await delete_file_api(tgt);state.items=state.items.filter(x=>x.target!==tgt);if(state.background===tgt)state.background='background.png';}
  close_modal();await fetch_server_files();await apply_state();show_status('Удалено с сервера');
}
async function delete_hidden_item(i){
  const it=state.items[i];if(!it)return;
  const tgt=it.target;state.items.splice(i,1);selected_idx=-1;
  if(tgt&&tgt.startsWith('uploads/')){await delete_file_api(tgt);state.items=state.items.filter(x=>x.target!==tgt);if(state.background===tgt)state.background='background.png';}
  await fetch_server_files();await apply_state();show_status('Удалено с сервера');
}
async function delete_server_file_now(rel){
  await delete_file_api(rel);
  const refs=state.items.some(x=>x.target===rel)||state.background===rel;
  if(refs){state.items=state.items.filter(x=>x.target!==rel);selected_idx=-1;if(state.background===rel)state.background='background.png';await fetch_server_files();await apply_state();}
  else{await fetch_server_files();if(lib_open)render_library();}
  show_status('Файл удалён с сервера');
}
)html";

    html += R"html(
function update_block_geom(i){
  const el=document.getElementById('blk-'+i),it=state.items[i];if(!el||!it)return;
  el.style.left=Math.round(it.x*sx())+'px';el.style.top=Math.round(it.y*sy())+'px';
  el.style.width=Math.round(it.w*sx())+'px';el.style.height=Math.round(it.h*sy())+'px';
  el.style.zIndex=String(it.z||0);el.classList.toggle('sched-off',!is_active(it));
  const meta=el.querySelector('.ph-meta');
  if(meta){const ref=it.refresh_sec>0?` · автообн. ${it.refresh_sec} сек`:'';meta.textContent=`${it.w}×${it.h} · Z:${it.z||0}${ref}`;}
}
function render_stage(){
  const st=document.getElementById('stage');
  st.style.backgroundImage=state.background?`url('${media_url(state.background,true)}')`:'none';
  st.innerHTML='';view_refresh_ts={};update_lib_badge();
  if(selected_idx>=state.items.length||(selected_idx>=0&&state.items[selected_idx].hidden))selected_idx=-1;
  const now_ms=Date.now();
  state.items.forEach((it,i)=>{
    if(it.hidden)return;
    view_refresh_ts[i]=now_ms;
    const el=document.createElement('div');el.id='blk-'+i;
    el.className='blk'+(is_active(it)?'':' sched-off')+(edit_mode&&selected_idx===i?' selected':'');
    el.style.left=Math.round(it.x*sx())+'px';el.style.top=Math.round(it.y*sy())+'px';
    el.style.width=Math.round(it.w*sx())+'px';el.style.height=Math.round(it.h*sy())+'px';el.style.zIndex=String(it.z||0);
    if(it.type==='image'){
      if(it.target){const img=document.createElement('img');img.src=media_url(it.target,true);el.appendChild(img);}
      else{const ph=document.createElement('div');ph.className='edit-ph';ph.innerHTML='<div class="ph-ico">🖼</div><div class="ph-url">Картинка не выбрана</div>';el.appendChild(ph);}
    }else if(edit_mode){
      const ph=document.createElement('div');ph.className='edit-ph';
      const ico=it.type==='url'?'🌐':'📄',ref=it.refresh_sec>0?` · автообн. ${it.refresh_sec} сек`:'';
      ph.innerHTML=`<div class="ph-ico">${ico}</div><div class="ph-url">${esc_html(it.target)}</div><div class="ph-meta">${it.w}×${it.h} · Z:${it.z||0}${ref}</div>`;
      el.appendChild(ph);
    }else{
      const ifr=document.createElement('iframe');ifr.src=it.type==='file'?media_url(it.target,true):it.target;
      ifr.setAttribute('allowfullscreen','');ifr.setAttribute('allow','fullscreen; autoplay');el.appendChild(ifr);
    }
    const ov=document.createElement('div');ov.className='overlay';ov.title='Клик — выбрать (Del удалить с сервера, Shift+Del скрыть); двойной клик — настройки';
    const start_drag=(e,rsz)=>{
      if(!edit_mode||e.button!==0)return;e.stopPropagation();select_item(i);
      const sX=e.clientX,sY=e.clientY,ox=it.x,oy=it.y,ow=it.w,oh=it.h;let dr=false;
      window.onmousemove=me=>{
        if(!dr&&Math.abs(me.clientX-sX)<3&&Math.abs(me.clientY-sY)<3)return;
        if(!dr){dr=true;document.body.classList.add('dragging');}
        const dx=Math.round((me.clientX-sX)/sx()),dy=Math.round((me.clientY-sY)/sy());
        if(rsz){it.w=Math.max(16,Math.min(state.width-it.x,ow+dx));it.h=Math.max(16,Math.min(state.height-it.y,oh+dy));}
        else{it.x=Math.max(0,Math.min(state.width-it.w,ox+dx));it.y=Math.max(0,Math.min(state.height-it.h,oy+dy));}
        update_block_geom(i);
      };
      window.onmouseup=()=>{document.body.classList.remove('dragging');window.onmousemove=window.onmouseup=null;if(dr)set_dirty(true);};
    };
    ov.onmousedown=e=>start_drag(e,false);ov.ondblclick=e=>{if(!edit_mode)return;e.stopPropagation();open_item_modal(i);};
    const rsz=document.createElement('div');rsz.className='rsz';rsz.onmousedown=e=>start_drag(e,true);
    el.appendChild(ov);el.appendChild(rsz);st.appendChild(el);
  });
  update_hotkey_bar();
}
document.getElementById('stage').addEventListener('mousedown',e=>{if(edit_mode&&e.target===e.currentTarget)select_item(-1);});
)html";

    html += R"html(
async function toggle_library(){if(lib_open)close_library();else await open_library(lib_tab);}
async function open_library(tab){if(tab)lib_tab=tab;lib_open=true;await fetch_server_files();render_library();document.getElementById('lib-drawer').classList.add('open');}
function close_library(){lib_open=false;document.getElementById('lib-drawer').classList.remove('open');}
function start_lib_drag(e,mode,pl){
  if(!edit_mode||e.button!==0||e.target.closest('button'))return;e.preventDefault();
  const sX=e.clientX,sY=e.clientY,drw=document.getElementById('lib-drawer'),gh=document.getElementById('drag-ghost');let dr=false;
  window.onmousemove=me=>{
    if(!dr&&Math.abs(me.clientX-sX)<5&&Math.abs(me.clientY-sY)<5)return;
    if(!dr){dr=true;document.body.classList.add('dragging');
      if(mode==='file'){const f=server_files[pl];gh.innerHTML=(f.kind==='image'?`<img src="${media_url(f.path)}">`:'<span>📄</span>')+`<span style="overflow:hidden;text-overflow:ellipsis;white-space:nowrap;">${esc_html(f.name)}${f.w>0&&f.h>0?` (${f.w}×${f.h})`:''}</span>`;}
      else{const it=state.items[pl];gh.innerHTML=(it.type==='image'?`<img src="${media_url(it.target)}">`:`<span>${it.type==='url'?'🌐':'📄'}</span>`)+`<span style="overflow:hidden;text-overflow:ellipsis;white-space:nowrap;">${esc_html(it.target)}</span>`;}
      gh.classList.add('active');
    }
    gh.style.left=(me.clientX+12)+'px';gh.style.top=(me.clientY+12)+'px';
  };
  window.onmouseup=async me=>{
    window.onmousemove=window.onmouseup=null;document.body.classList.remove('dragging');gh.classList.remove('active');
    if(!dr||me.clientX<=drw.getBoundingClientRect().right)return;
    const dX=Math.round(me.clientX/sx()),dY=Math.round(me.clientY/sy()),mz=state.items.reduce((m,x)=>Math.max(m,x.z||0),0);
    if(mode==='file'){
      const f=server_files[pl];if(!f||(f.kind!=='image'&&f.kind!=='file'))return;
      let w=420,h=300;if(f.kind==='image'){const d=await get_image_dims(f.path,f.w,f.h);w=d.w;h=d.h;}
      state.items.push({type:f.kind==='image'?'image':'file',x:Math.max(0,Math.min(state.width-w,Math.round(dX-w/2))),y:Math.max(0,Math.min(state.height-h,Math.round(dY-h/2))),w,h,target:f.path,schedule_mode:'always',start_dt:'',end_dt:'',refresh_sec:0,z:mz+1,hidden:false});
      selected_idx=state.items.length-1;render_stage();if(lib_open)render_library();set_dirty(true);show_status('Добавлено (нажмите «Сохранить»)');
    }else{
      const it=state.items[pl];if(!it)return;it.hidden=false;if(is_expired(it)){it.schedule_mode='always';it.end_dt='';}
      it.z=mz+1;it.x=Math.max(0,Math.min(state.width-it.w,Math.round(dX-it.w/2)));it.y=Math.max(0,Math.min(state.height-it.h,Math.round(dY-it.h/2)));
      selected_idx=pl;render_stage();if(lib_open)render_library();set_dirty(true);show_status('На экране (нажмите «Сохранить»)');
    }
  };
}
function render_library(){
  const drw=document.getElementById('lib-drawer'),hid=[];
  state.items.forEach((it,idx)=>{if(it.hidden)hid.push({it,idx});});
  let body='';
  if(lib_tab==='files'){
    const rows=!server_files.length?'<div class="empty-note">Загрузите HTML/картинки выше или нажмите Ctrl+V, чтобы вставить фото из буфера.</div>':server_files.map((f,fi)=>{
      const on=state.items.some(x=>!x.hidden&&x.target===f.path),hd=state.items.some(x=>x.hidden&&x.target===f.path);
      const b=on?'<span class="badge ok">На экране</span>':(hd?'<span class="badge hid">Скрыт</span>':'<span class="badge">Свободен</span>');
      const th=f.kind==='image'?`<img class="lib-thumb" src="${media_url(f.path)}" alt="">`:`<div class="lib-thumb">${f.kind==='file'?'📄':'📦'}</div>`;
      const dm=f.kind==='image'&&f.w>0&&f.h>0?`<span>${f.w}×${f.h}</span>`:'',cd=f.kind==='image'||f.kind==='file';
      const ep=f.path.replace(/\\/g,'\\\\').replace(/'/g,"\\'");
      return `<div class="lib-row${cd?' draggable':''}" ${cd?`onmousedown="start_lib_drag(event,'file',${fi})"`:''} title="${cd?'Перетащите на экран':''}">
        <div class="lib-info">${th}<div class="lib-meta"><div class="lib-title" title="${esc_html(f.path)}">${esc_html(f.name)}</div><div class="lib-sub">${b}${dm}<span>${fmt_size(f.size)}</span></div></div></div>
        <div class="lib-acts"><button class="danger sm" onclick="delete_server_file_now('${ep}')" title="Удалить файл с сервера">✕</button></div></div>`;
    }).join('');
    body=`<div id="lib-drop-zone" class="drop-zone" onclick="trigger_upload()">+ Загрузить HTML / картинки / GIF<br><span style="font-size:11px;color:#8996a8;">перетащите с ПК или нажмите Ctrl+V</span></div>
      <div class="lib-hint">Перетащите файл мышкой из списка на экран:</div><div class="lib-list">${rows}</div>`;
  }else{
    const rows=!hid.length?'<div class="empty-note">Скрытых и завершённых по времени элементов пока нет.</div>':hid.map(({it,idx})=>{
      const b=is_expired(it)?'<span class="badge exp">Истёк срок</span>':'<span class="badge hid">Скрыт</span>';
      const tl=it.type==='url'?'URL':(it.type==='file'?'HTML':'IMG');
      const th=it.type==='image'?`<img class="lib-thumb" src="${media_url(it.target)}" alt="">`:`<div class="lib-thumb">${it.type==='url'?'🌐':'📄'}</div>`;
      const sc=it.schedule_mode==='range'?`<span>${fmt_dt_ru(it.start_dt)||'…'} — ${fmt_dt_ru(it.end_dt)||'…'}</span>`:'';
      return `<div class="lib-row draggable" onmousedown="start_lib_drag(event,'hidden',${idx})" title="Перетащите обратно на экран">
        <div class="lib-info">${th}<div class="lib-meta"><div class="lib-title" title="${esc_html(it.target)}">${esc_html(it.target)}</div><div class="lib-sub"><span class="badge">${tl}</span>${b}${sc}</div></div></div>
        <div class="lib-acts"><button class="sm" onclick="open_item_modal(${idx})" title="Настройки">⚙</button><button class="danger sm" onclick="delete_hidden_item(${idx})" title="Удалить с сервера">✕</button></div></div>`;
    }).join('');
    body=`<div class="lib-hint">Перетащите скрытый элемент мышкой обратно на экран:</div><div class="lib-list">${rows}</div>`;
  }
  drw.innerHTML=`<div class="drawer-hdr"><span>Библиотека</span><button class="sm" onclick="close_library()">✕</button></div>
    <div class="lib-quick"><button class="primary" onclick="add_item('url')">+ Ссылка</button><button onclick="add_item('image')">+ Картинка</button><button onclick="paste_from_clipboard_btn()" title="Вставить картинку из буфера обмена (Ctrl+V)">📋</button></div>
    <div class="tabs"><button class="tab-btn${lib_tab==='files'?' active':''}" onclick="open_library('files')">Файлы (${server_files.length})</button>
    <button class="tab-btn${lib_tab==='hidden'?' active':''}" onclick="open_library('hidden')">Скрытые (${hid.length})</button></div>${body}`;
  const dz=document.getElementById('lib-drop-zone');
  if(dz){dz.ondragover=e=>{e.preventDefault();dz.classList.add('over');};dz.ondragleave=()=>dz.classList.remove('over');dz.ondrop=e=>{e.preventDefault();dz.classList.remove('over');if(e.dataTransfer&&e.dataTransfer.files.length)upload_to_library(e.dataTransfer.files);};}
}
)html";

    html += R"html(
function stop_upd_poll(){if(upd_poll_timer){clearInterval(upd_poll_timer);upd_poll_timer=null;}}
function close_modal(){stop_upd_poll();modal_item_idx=-1;close_calendar();document.getElementById('modal-box').classList.remove('wide');document.getElementById('modal-bg').classList.remove('open');}
function set_z_front(i){const it=state.items[i];if(!it)return;it.z=state.items.reduce((m,x)=>Math.max(m,x.z||0),0)+1;document.getElementById('m-z').value=it.z;update_block_geom(i);set_dirty(true);}
function set_z_back(i){const it=state.items[i];if(!it)return;it.z=state.items.reduce((m,x)=>Math.min(m,x.z||0),0)-1;document.getElementById('m-z').value=it.z;update_block_geom(i);set_dirty(true);}
let cal={y:2026,m:0,d:1,h:12,min:0,cb:null};
function open_calendar(iso,cb){const now=new Date(),m=(iso||'').match(/^(\d{4})-(\d{2})-(\d{2})T(\d{2}):(\d{2})/);cal=m?{y:+m[1],m:+m[2]-1,d:+m[3],h:+m[4],min:+m[5],cb}:{y:now.getFullYear(),m:now.getMonth(),d:now.getDate(),h:now.getHours(),min:now.getMinutes(),cb};render_calendar();document.getElementById('cal-bg').classList.add('open');}
function close_calendar(){document.getElementById('cal-bg').classList.remove('open');}
function cal_shift(d){cal.m+=d;if(cal.m<0){cal.m=11;cal.y--;}if(cal.m>11){cal.m=0;cal.y++;}const md=new Date(cal.y,cal.m+1,0).getDate();if(cal.d>md)cal.d=md;render_calendar();}
function cal_apply(){const p=n=>String(n).padStart(2,'0');if(cal.cb)cal.cb(`${cal.y}-${p(cal.m+1)}-${p(cal.d)}T${p(+document.getElementById('cal-hr').value)}:${p(+document.getElementById('cal-min').value)}`);close_calendar();}
function render_calendar(){
  const t=new Date(),fd=(new Date(cal.y,cal.m,1).getDay()+6)%7,dm=new Date(cal.y,cal.m+1,0).getDate();
  let c=['Пн','Вт','Ср','Чт','Пт','Сб','Вс'].map(w=>`<div class="cal-dow">${w}</div>`).join('')+'<div></div>'.repeat(fd);
  for(let d=1;d<=dm;d++)c+=`<button type="button" class="cal-day${d===t.getDate()&&cal.m===t.getMonth()&&cal.y===t.getFullYear()?' today':''}${d===cal.d?' sel':''}" onclick="cal.d=${d};render_calendar()">${d}</button>`;
  let hrs='',mins='';for(let h=0;h<24;h++)hrs+=`<option value="${h}"${h===cal.h?' selected':''}>${String(h).padStart(2,'0')}</option>`;
  for(let m=0;m<60;m++)mins+=`<option value="${m}"${m===cal.min?' selected':''}>${String(m).padStart(2,'0')}</option>`;
  document.getElementById('cal-box').innerHTML=`<div class="cal-top"><button type="button" onclick="cal_shift(-1)">‹</button><span>${MONTHS_RU[cal.m]} ${cal.y}</span><button type="button" onclick="cal_shift(1)">›</button></div>
    <div class="cal-grid">${c}</div><div class="cal-time"><span>Время:</span><select id="cal-hr" onchange="cal.h=+this.value">${hrs}</select><span>:</span><select id="cal-min" onchange="cal.min=+this.value">${mins}</select></div>
    <div class="cal-foot"><button type="button" onclick="if(cal.cb)cal.cb('');close_calendar()">Очистить</button><button type="button" onclick="if(cal.cb)cal.cb(now_iso_minute());close_calendar()">Сейчас</button><button type="button" class="primary" onclick="cal_apply()">Выбрать</button></div>`;
}
function read_modal_into_item(i){
  const it=state.items[i];if(!it)return;
  it.type=document.getElementById('m-type').value;it.target=document.getElementById('m-target').value.trim();
  if(it.type==='url'&&it.target&&!/^[a-zA-Z]+:\/\//.test(it.target))it.target='https://'+it.target;
  it.schedule_mode=document.getElementById('m-sched').value;it.start_dt=document.getElementById('m-start-iso').value;it.end_dt=document.getElementById('m-end-iso').value;
  it.refresh_sec=Math.max(0,parseInt(document.getElementById('m-refresh').value||'0',10)||0);
  it.x=+document.getElementById('m-x').value;it.y=+document.getElementById('m-y').value;
  it.w=Math.max(16,+document.getElementById('m-w').value);it.h=Math.max(16,+document.getElementById('m-h').value);
  it.z=parseInt(document.getElementById('m-z').value||'0',10)||0;
}
function save_modal_item(i,show){read_modal_into_item(i);const it=state.items[i];if(it&&show){it.hidden=false;if(is_expired(it)){it.schedule_mode='always';it.end_dt='';}}close_modal();render_stage();if(lib_open)render_library();set_dirty(true);show_status('Применено (нажмите «Сохранить»)');}
async function auto_fit_img(i){const it=state.items[i],t=document.getElementById('m-target').value.trim();if(!it||!t)return;const d=await get_image_dims(t,0,0);it.w=d.w;it.h=d.h;document.getElementById('m-w').value=d.w;document.getElementById('m-h').value=d.h;update_block_geom(i);set_dirty(true);}
function pick_dt(i,k){const isoEl=document.getElementById('m-'+k+'-iso'),dispEl=document.getElementById('m-'+k+'-disp');open_calendar(isoEl.value,iso=>{isoEl.value=iso;dispEl.value=fmt_dt_ru(iso);if(state.items[i]){state.items[i][k+'_dt']=iso;update_block_geom(i);set_dirty(true);}});}
)html";

    html += R"html(
async function open_item_modal(i){
  const it=state.items[i];if(!it)return;
  stop_upd_poll();modal_item_idx=i;
  document.getElementById('modal-box').classList.remove('wide');
  const lbl=it.type==='url'?'URL:':(it.type==='image'?'Файл / URL:':'Файл:');
  const ph=it.type==='image'?'uploads/pic.png, https://... или Ctrl+V':(it.type==='url'?'https://...':'demo_local.html');
  document.getElementById('modal-box').innerHTML=`<div class="modal-hdr"><span>Настройки элемента #${i+1}${it.hidden?' (в Библиотеке)':''}</span><button onclick="close_modal()">✕</button></div>
    <div class="row"><label>Тип:</label><select id="m-type"><option value="url">Ссылка (URL)</option><option value="file">HTML файл</option><option value="image">Картинка / GIF</option></select></div>
    <div class="row"><label>${lbl}</label><input type="text" id="m-target" placeholder="${ph}"></div>
    ${it.type!=='url'?'<div class="row"><label>Из библиотеки:</label><select id="m-lib-pick"><option value="">— Выбрать загруженный файл —</option></select></div>':''}
    ${it.type==='image'?'<div class="row"><label>Загрузить / буфер:</label><input type="file" id="m-up-img" accept="image/*" style="flex:1;min-width:0;"><button type="button" onclick="paste_from_clipboard_btn()" title="Вставить картинку из буфера обмена (или нажмите Ctrl+V)">📋 Из буфера</button></div>':''}
    <div class="row"><label>Обновлять (сек):</label><input type="number" min="0" id="m-refresh" title="0 — выключено; для картинок кэш сбрасывается полностью"></div>
    <div class="row"><label>Показ:</label><select id="m-sched"><option value="always">Всегда</option><option value="range">По расписанию</option></select></div>
    <div id="m-sched-box" style="display:${it.schedule_mode==='range'?'flex':'none'};flex-direction:column;gap:8px;">
      <div class="row"><label>Начало:</label><input type="hidden" id="m-start-iso"><input type="text" id="m-start-disp" class="dt-inp" readonly placeholder="Не задано" onclick="pick_dt(${i},'start')"><button type="button" onclick="pick_dt(${i},'start')">📅</button></div>
      <div class="row"><label>Конец:</label><input type="hidden" id="m-end-iso"><input type="text" id="m-end-disp" class="dt-inp" readonly placeholder="Не задано" onclick="pick_dt(${i},'end')"><button type="button" onclick="pick_dt(${i},'end')">📅</button></div>
    </div>
    <div class="row"><label>Позиция:</label>X:<input class="num" type="number" id="m-x">Y:<input class="num" type="number" id="m-y"></div>
    <div class="row"><label>Размер:</label>W:<input class="num" type="number" id="m-w">H:<input class="num" type="number" id="m-h">${it.type==='image'?`<button type="button" class="sm" onclick="auto_fit_img(${i})">Авто</button>`:''}</div>
    <div class="row"><label>Слой (Z):</label><input class="num" type="number" id="m-z"><button type="button" onclick="set_z_back(${i})">Назад</button><button type="button" onclick="set_z_front(${i})">Вперёд</button></div>
    <div class="modal-foot"><div class="foot-grp">${it.hidden?`<button class="warn" onclick="save_modal_item(${i},true)">На экран</button>`:`<button class="warn" onclick="hide_item(${i})">Скрыть</button>`}
      <button class="danger" onclick="delete_item(${i})">Удалить</button></div><button class="primary" onclick="save_modal_item(${i},false)">Применить</button></div>`;
  const g=id=>document.getElementById(id);
  g('m-type').value=it.type;g('m-target').value=it.target;g('m-refresh').value=it.refresh_sec||0;g('m-sched').value=it.schedule_mode||'always';
  g('m-start-iso').value=it.start_dt||'';g('m-start-disp').value=fmt_dt_ru(it.start_dt);g('m-end-iso').value=it.end_dt||'';g('m-end-disp').value=fmt_dt_ru(it.end_dt);
  g('m-x').value=it.x;g('m-y').value=it.y;g('m-w').value=it.w;g('m-h').value=it.h;g('m-z').value=it.z||0;
  document.getElementById('modal-bg').classList.add('open');
  g('m-type').onchange=e=>{it.type=e.target.value;render_stage();set_dirty(true);open_item_modal(i);};
  g('m-target').oninput=e=>{it.target=e.target.value;set_dirty(true);};
  g('m-target').onchange=async e=>{it.target=e.target.value.trim();if(it.type==='image'&&/^https?:\/\//i.test(it.target)){const d=await get_image_dims(it.target,0,0);it.w=d.w;it.h=d.h;g('m-w').value=d.w;g('m-h').value=d.h;}render_stage();set_dirty(true);};
  g('m-refresh').oninput=e=>{it.refresh_sec=Math.max(0,+e.target.value||0);update_block_geom(i);set_dirty(true);};
  g('m-sched').onchange=e=>{it.schedule_mode=e.target.value;g('m-sched-box').style.display=it.schedule_mode==='range'?'flex':'none';update_block_geom(i);set_dirty(true);};
  if(g('m-up-img'))g('m-up-img').onchange=async e=>{if(!e.target.files[0])return;show_status('Загрузка...');const p=await upload_single_file(e.target.files[0]);if(p){it.target=p;g('m-target').value=p;const d=await get_image_dims(p,0,0);it.w=d.w;it.h=d.h;g('m-w').value=d.w;g('m-h').value=d.h;render_stage();set_dirty(true);show_status('Картинка загружена');}};
  if(g('m-lib-pick')){
    const files=await fetch_server_files();
    files.filter(f=>it.type==='image'?f.kind==='image':f.kind==='file').forEach(f=>{const o=document.createElement('option');o.value=f.path;o.textContent=`${f.name} (${fmt_size(f.size)}${f.w>0&&f.h>0?`, ${f.w}×${f.h}`:''})`;if(it.target===f.path)o.selected=true;g('m-lib-pick').appendChild(o);});
    g('m-lib-pick').onchange=async e=>{if(!e.target.value)return;it.target=e.target.value;g('m-target').value=e.target.value;if(it.type==='image'){const f=files.find(x=>x.path===e.target.value),d=await get_image_dims(e.target.value,f?f.w:0,f?f.h:0);it.w=d.w;it.h=d.h;g('m-w').value=d.w;g('m-h').value=d.h;}render_stage();set_dirty(true);};
  }
  g('m-x').oninput=e=>{it.x=+e.target.value;update_block_geom(i);set_dirty(true);};g('m-y').oninput=e=>{it.y=+e.target.value;update_block_geom(i);set_dirty(true);};
  g('m-w').oninput=e=>{it.w=Math.max(16,+e.target.value);update_block_geom(i);set_dirty(true);};g('m-h').oninput=e=>{it.h=Math.max(16,+e.target.value);update_block_geom(i);set_dirty(true);};
  g('m-z').oninput=e=>{it.z=parseInt(e.target.value||'0',10)||0;update_block_geom(i);set_dirty(true);};
}
)html";

    html += R"html(
function open_screen_modal(){
  stop_upd_poll();modal_item_idx=-1;document.getElementById('modal-box').classList.remove('wide');
  const dw=state.screen_w||state.width,dh=state.screen_h||state.height,prev={...saved_screen_snap};
  document.getElementById('modal-box').innerHTML=`<div class="modal-hdr"><span>Настройки экрана и фона</span><button onclick="close_modal()">✕</button></div>
    <div class="row"><label>Фон (файл / URL):</label><input type="text" id="m-bg" placeholder="background.png, https://... или Ctrl+V"></div>
    <div class="row"><label>Загрузить / буфер:</label><input type="file" id="m-up-bg" accept="image/*" style="flex:1;min-width:0;"><button type="button" onclick="paste_from_clipboard_btn()">📋 Из буфера</button></div>
    <div class="row"><label>Размер фона:</label><select id="m-size-mode"><option value="auto">Auto Detect (${dw}×${dh})</option><option value="manual">Вручную</option></select></div>
    <div class="row"><label>Сетка:</label>W:<input class="num" type="number" id="m-sw">H:<input class="num" type="number" id="m-sh"></div>
    <div class="modal-foot"><button type="button" id="m-revert-sz">Вернуть (${prev.width}×${prev.height})</button>
    <button class="primary" onclick="close_modal();render_stage();set_dirty(true);show_status('Применено (нажмите «Сохранить»)');">Применить</button></div>`;
  const bg=document.getElementById('m-bg'),md=document.getElementById('m-size-mode'),sw=document.getElementById('m-sw'),sh=document.getElementById('m-sh');
  const sync=()=>{bg.value=state.background;md.value=state.auto_size?'auto':'manual';if(state.auto_size){state.width=dw;state.height=dh;}sw.value=state.width;sh.value=state.height;sw.disabled=sh.disabled=!!state.auto_size;};
  sync();document.getElementById('modal-bg').classList.add('open');
  bg.oninput=e=>{state.background=e.target.value.trim();document.getElementById('stage').style.backgroundImage=state.background?`url('${media_url(state.background,true)}')`:'none';set_dirty(true);};
  document.getElementById('m-up-bg').onchange=async e=>{if(!e.target.files[0])return;show_status('Загрузка...');const p=await upload_single_file(e.target.files[0]);if(p){state.background=p;bg.value=p;document.getElementById('stage').style.backgroundImage=`url('${media_url(p,true)}')`;set_dirty(true);show_status('Фон загружен');}};
  md.onchange=e=>{state.auto_size=e.target.value==='auto';sync();render_stage();set_dirty(true);};
  sw.onchange=e=>{state.auto_size=false;state.width=Math.max(640,+e.target.value||640);sync();render_stage();set_dirty(true);};
  sh.onchange=e=>{state.auto_size=false;state.height=Math.max(480,+e.target.value||480);sync();render_stage();set_dirty(true);};
  document.getElementById('m-revert-sz').onclick=()=>{state.width=prev.width;state.height=prev.height;state.auto_size=prev.auto_size;state.background=prev.background;sync();render_stage();show_status('Возвращён прежний размер');};
}
async function open_settings_modal(){
  stop_upd_poll();modal_item_idx=-1;document.getElementById('modal-box').classList.remove('wide');await check_auth();
  const r=await fetch('/api/state');if(r.ok){const f=await r.json();state.version=f.version||state.version;state.hb_time=f.hb_time||'';state.hb_status=f.hb_status||'Не отправлялся';state.update_url=f.update_url||'';}
  const st=state.hb_time?`${state.hb_status} (${state.hb_time})`:(state.hb_status||'Не отправлялся');
  document.getElementById('modal-box').innerHTML=`<div class="modal-hdr"><span>Настройки панели (v${esc_html(state.version)})</span><button onclick="close_modal()">✕</button></div>
    <div style="font-weight:bold;font-size:12px;color:#8ec5ff;">Авторизация (вход в админку)</div>
    <div class="row"><label>Логин:</label><input type="text" id="m-au" autocomplete="off"></div>
    <div class="row"><label>Новый пароль:</label><input type="password" id="m-ap1" placeholder="Пусто — оставить прежний" autocomplete="new-password"></div>
    <div class="row"><label>Повтор пароля:</label><input type="password" id="m-ap2" placeholder="Повторите новый пароль" autocomplete="new-password"></div>
    <div class="row"><label></label><label style="width:auto;display:flex;align-items:center;gap:6px;cursor:pointer;color:#ddd;"><input type="checkbox" id="m-aoff" style="flex:none;"> Отключить запрос пароля</label></div>
    <div class="err" id="m-aerr"></div>
    <div style="border-top:1px solid #353b45;padding-top:8px;font-weight:bold;font-size:12px;color:#8ec5ff;">Мониторинг работы (Heartbeat)</div>
    <div class="row"><label>URL сервера:</label><input type="text" id="m-hb-url" placeholder="https://monitor.example.com/ping?id=panel1"></div>
    <div class="row"><label>Интервал (сек):</label><input class="num" type="number" min="0" max="86400" id="m-hb-sec"><span style="font-size:11px;color:#9aa6b8;">0 — выкл.</span></div>
    <div class="hint-box">Последний статус: <span style="color:#dce4f0;">${esc_html(st)}</span></div>
    <div style="border-top:1px solid #353b45;padding-top:8px;font-weight:bold;font-size:12px;color:#8ec5ff;">Обновление программы (текущая: v${esc_html(state.version)})</div>
    <div class="row"><label>URL обновлений:</label><input type="text" id="m-upd-url" placeholder="https://api.github.com/repos/USER/REPO/releases/latest"></div>
    <div class="row"><label>По сети:</label><button type="button" id="m-upd-chk" onclick="check_updates_click()">Проверить</button><button type="button" id="m-upd-inst" class="primary" style="display:none;" onclick="install_update_click()">Установить обновление</button></div>
    <div class="row"><label>Вручную (.exe):</label><input type="file" id="m-upd-file" accept=".exe" style="flex:1;min-width:0;"><button type="button" class="warn" onclick="upload_update_click()">Обновить файлом</button></div>
    <div class="hint-box" id="m-upd-box">Статус: проверка не выполнялась</div>
    <div style="border-top:1px solid #353b45;padding-top:8px;font-weight:bold;font-size:12px;color:#8ec5ff;">Журнал событий (panel.log)</div>
    <div class="row"><label>Логи работы:</label><button type="button" onclick="open_logs_modal()">Открыть лог</button><button type="button" onclick="window.open('/api/logs?download=1','_blank')">Скачать panel.log</button></div>
    <div class="modal-foot"><button type="button" onclick="close_modal()">Отмена</button><button class="primary" onclick="save_settings_modal()">Сохранить</button></div>`;
  const au=document.getElementById('m-au'),ap1=document.getElementById('m-ap1'),ap2=document.getElementById('m-ap2'),aoff=document.getElementById('m-aoff');
  au.value=auth_user||'admin';aoff.checked=!auth_enabled;
  const sync_a=()=>{ap1.disabled=ap2.disabled=aoff.checked;if(aoff.checked){ap1.value='';ap2.value='';}};
  sync_a();aoff.onchange=sync_a;
  document.getElementById('m-hb-url').value=state.heartbeat_url||'';document.getElementById('m-hb-sec').value=state.heartbeat_sec||60;
  document.getElementById('m-upd-url').value=state.update_url||'';
  document.getElementById('modal-bg').classList.add('open');
  refresh_update_status();
}
)html";

    html += R"html(
async function refresh_update_status(){
  const box=document.getElementById('m-upd-box');if(!box)return;
  const r=await fetch('/api/update/status?t='+Date.now());
  if(r.status===401){stop_upd_poll();is_authed=false;sync_auth_ui();open_login_modal();return;}
  if(!r.ok)return;
  const d=await r.json();
  const inst=document.getElementById('m-upd-inst'),chk=document.getElementById('m-upd-chk');
  let html_st=`<b>Статус:</b> <span style="color:#dce4f0;">${esc_html(d.message||d.state)}</span>`;
  if(d.latest_version)html_st+=` · <b>На сервере:</b> ${esc_html(d.latest_version)}`;
  if(d.notes)html_st+=`<br><span style="color:#b8c4d4;">${esc_html(d.notes).replace(/\n/g,'<br>')}</span>`;
  box.innerHTML=html_st;
  const busy=(d.state==='checking'||d.state==='downloading'||d.state==='applying');
  if(chk)chk.disabled=busy;
  if(inst){inst.style.display=(d.state==='available')?'inline-block':'none';inst.disabled=busy;}
  if(d.state==='applying'){
    stop_upd_poll();
    box.innerHTML='<b style="color:#7cd992;">Обновление установлено, панель перезапускается...</b> Страница обновится автоматически через 5 сек.';
    setTimeout(()=>location.reload(),5500);
  }else if(busy&&!upd_poll_timer){
    upd_poll_timer=setInterval(refresh_update_status,900);
  }else if(!busy){
    stop_upd_poll();
  }
}
async function check_updates_click(){
  const url=document.getElementById('m-upd-url').value.trim();
  if(!url){document.getElementById('m-upd-box').innerHTML='<span style="color:#ff6b6b;">Укажите URL обновлений (GitHub releases/latest или version.json)</span>';return;}
  state.update_url=url;
  const r=await fetch('/api/update/check',{method:'POST',body:'update_url='+encodeURIComponent(url)});
  if(r.status===401){is_authed=false;sync_auth_ui();open_login_modal();return;}
  await refresh_update_status();
  if(!upd_poll_timer)upd_poll_timer=setInterval(refresh_update_status,900);
}
async function install_update_click(){
  if(!confirm('Скачать новую версию и перезапустить панель? Настройки и файлы сохранятся.'))return;
  const r=await fetch('/api/update/install',{method:'POST'});
  if(r.status===401){is_authed=false;sync_auth_ui();open_login_modal();return;}
  await refresh_update_status();
  if(!upd_poll_timer)upd_poll_timer=setInterval(refresh_update_status,900);
}
async function upload_update_click(){
  const inp=document.getElementById('m-upd-file');
  if(!inp||!inp.files||!inp.files[0]){show_status('Выберите файл .exe');return;}
  if(!confirm('Заменить программу выбранным файлом и перезапустить панель?'))return;
  const box=document.getElementById('m-upd-box');
  if(box)box.innerHTML='<b>Загрузка файла обновления на панель...</b>';
  const r=await fetch('/api/update/upload',{method:'POST',body:inp.files[0]});
  if(r.status===401){is_authed=false;sync_auth_ui();open_login_modal();return;}
  const d=await r.json().catch(()=>({}));
  if(!r.ok||!d.ok){if(box)box.innerHTML=`<span style="color:#ff6b6b;">${esc_html(d.error||'Ошибка обновления')}</span>`;return;}
  if(box)box.innerHTML='<b style="color:#7cd992;">Файл принят, панель перезапускается...</b> Страница обновится через 5 сек.';
  setTimeout(()=>location.reload(),5500);
}
async function open_logs_modal(){
  stop_upd_poll();modal_item_idx=-1;
  const mb=document.getElementById('modal-box');mb.classList.add('wide');
  mb.innerHTML=`<div class="modal-hdr"><span>Журнал событий (panel.log)</span><button onclick="close_modal()">✕</button></div>
    <pre id="m-log-pre" style="margin:0;height:52vh;overflow:auto;background:#0d1014;border:1px solid #353b45;border-radius:4px;padding:8px;font-family:Consolas,monospace;font-size:11px;color:#cfd8e3;white-space:pre-wrap;word-break:break-all;">Загрузка...</pre>
    <div class="modal-foot"><div class="foot-grp"><button type="button" onclick="refresh_logs_modal()">Обновить</button><button type="button" onclick="window.open('/api/logs?download=1','_blank')">Скачать</button><button type="button" class="danger" onclick="clear_logs_modal()">Очистить</button></div>
    <button type="button" onclick="open_settings_modal()">Назад</button></div>`;
  document.getElementById('modal-bg').classList.add('open');
  await refresh_logs_modal();
}
async function refresh_logs_modal(){
  const pre=document.getElementById('m-log-pre');if(!pre)return;
  const r=await fetch('/api/logs?t='+Date.now());
  if(r.status===401){is_authed=false;sync_auth_ui();open_login_modal();return;}
  pre.textContent=r.ok?(await r.text()||'(журнал пуст)'):'Ошибка чтения журнала';
  pre.scrollTop=pre.scrollHeight;
}
async function clear_logs_modal(){
  const r=await fetch('/api/logs/clear',{method:'POST'});
  if(r.status===401){is_authed=false;sync_auth_ui();open_login_modal();return;}
  await refresh_logs_modal();show_status('Журнал очищен');
}
async function save_settings_modal(){
  const u=document.getElementById('m-au').value.trim(),p1=document.getElementById('m-ap1').value,p2=document.getElementById('m-ap2').value,off=document.getElementById('m-aoff').checked,err=document.getElementById('m-aerr');
  err.textContent='';
  if(!off&&!u){err.textContent='Логин не может быть пустым';return;}
  if(!off&&p1!==p2){err.textContent='Пароли не совпадают';return;}
  if(!off&&!auth_enabled&&!p1){err.textContent='Введите пароль для включения авторизации';return;}
  const hbu=document.getElementById('m-hb-url').value.trim(),hbs=Math.max(0,Math.min(86400,+document.getElementById('m-hb-sec').value||0));
  const upu=document.getElementById('m-upd-url').value.trim();
  const lines=['auth_user='+encodeURIComponent(u),'disable_auth='+(off?1:0),'heartbeat_url='+encodeURIComponent(hbu),'heartbeat_sec='+hbs,'update_url='+encodeURIComponent(upu)];
  if(!off&&p1)lines.push('auth_pass='+encodeURIComponent(p1));
  const r=await fetch('/api/settings',{method:'POST',body:lines.join('\n')});
  if(r.status===401){is_authed=false;sync_auth_ui();open_login_modal();return;}
  const d=await r.json().catch(()=>({}));
  if(!r.ok||!d.ok){err.textContent=d.error||'Ошибка сохранения';return;}
  auth_user=u;auth_enabled=!off;state.heartbeat_url=hbu;state.heartbeat_sec=hbs;state.update_url=upu;
  close_modal();show_status('Настройки сохранены!');
}
)html";

    html += R"html(
async function apply_state(){
  const lines=['width='+state.width,'height='+state.height,'auto_size='+(state.auto_size?1:0),'background='+encodeURIComponent(state.background),'heartbeat_url='+encodeURIComponent(state.heartbeat_url||''),'heartbeat_sec='+(state.heartbeat_sec||0),'update_url='+encodeURIComponent(state.update_url||'')];
  state.items.forEach(it=>lines.push('item='+[it.type,it.x,it.y,it.w,it.h,encodeURIComponent(it.target),it.schedule_mode||'always',encodeURIComponent(it.start_dt||''),encodeURIComponent(it.end_dt||''),it.refresh_sec||0,it.z||0,it.hidden?1:0].join('|')));
  const r=await fetch('/api/apply',{method:'POST',body:lines.join('\n')});
  if(r.status===401){is_authed=false;sync_auth_ui();open_login_modal();return;}
  if(r.ok){saved_screen_snap={width:state.width,height:state.height,auto_size:!!state.auto_size,background:state.background};set_dirty(false);show_status('Сохранено!');render_stage();if(lib_open)render_library();}
  else show_status('Ошибка сохранения');
}
async function reboot_pc(){if(!confirm('Точно перезагрузить компьютер, на котором запущена панель?'))return;const r=await fetch('/api/reboot',{method:'POST'});if(r.status===401){is_authed=false;sync_auth_ui();open_login_modal();return;}show_status('Команда перезагрузки отправлена...');}

window.addEventListener('paste',async e=>{
  if(!edit_mode||!is_authed)return;
  const items=(e.clipboardData&&e.clipboardData.items)?Array.from(e.clipboardData.items):[];
  const imgItem=items.find(x=>x.type&&x.type.startsWith('image/'));
  if(!imgItem)return;
  e.preventDefault();
  const f=imgItem.getAsFile();
  if(f)await handle_pasted_image(f);
});

window.addEventListener('keydown',e=>{
  if(!edit_mode||!is_authed)return;
  const tag=e.target&&e.target.tagName?e.target.tagName.toUpperCase():'';
  const in_inp=(tag==='INPUT'||tag==='TEXTAREA'||tag==='SELECT');
  const m_open=document.getElementById('modal-bg').classList.contains('open');
  const c_open=document.getElementById('cal-bg').classList.contains('open');
  if(e.key==='Escape'){
    if(c_open){close_calendar();return;}
    if(m_open){close_modal();return;}
    if(lib_open){close_library();return;}
    if(selected_idx>=0){select_item(-1);return;}
    return;
  }
  if((e.ctrlKey||e.metaKey)&&e.code==='KeyS'){e.preventDefault();if(!m_open)apply_state();return;}
  if(in_inp||m_open||c_open)return;
  if(selected_idx<0||!state.items[selected_idx]||state.items[selected_idx].hidden)return;
  const i=selected_idx,it=state.items[i];
  if(e.key==='Delete'||e.key==='Backspace'){
    e.preventDefault();
    if(e.shiftKey)hide_item(i);
    else delete_item(i);
  }else if(e.key==='Enter'){
    e.preventDefault();open_item_modal(i);
  }else if(e.key==='ArrowLeft'||e.key==='ArrowRight'||e.key==='ArrowUp'||e.key==='ArrowDown'){
    e.preventDefault();const st=e.shiftKey?10:1;
    if(e.key==='ArrowLeft')it.x=Math.max(0,it.x-st);
    else if(e.key==='ArrowRight')it.x=Math.min(state.width-it.w,it.x+st);
    else if(e.key==='ArrowUp')it.y=Math.max(0,it.y-st);
    else if(e.key==='ArrowDown')it.y=Math.min(state.height-it.h,it.y+st);
    update_block_geom(i);set_dirty(true);
  }else if(e.code==='BracketRight'||e.key==='PageUp'){
    e.preventDefault();it.z=state.items.reduce((m,x)=>Math.max(m,x.z||0),0)+1;update_block_geom(i);set_dirty(true);
  }else if(e.code==='BracketLeft'||e.key==='PageDown'){
    e.preventDefault();it.z=state.items.reduce((m,x)=>Math.min(m,x.z||0),0)-1;update_block_geom(i);set_dirty(true);
  }
});

window.onresize=()=>render_stage();
setInterval(()=>{
  let ex=false;const now_ms=Date.now();
  state.items.forEach((it,i)=>{
    if(!it.hidden&&is_expired(it)){it.hidden=true;ex=true;}
    else if(!it.hidden){
      update_block_geom(i);
      if(!edit_mode&&is_active(it)&&it.refresh_sec>0){
        const last=view_refresh_ts[i]||now_ms;
        if(now_ms-last>=it.refresh_sec*1000){
          view_refresh_ts[i]=now_ms;
          const el=document.getElementById('blk-'+i);
          if(el){
            if(it.type==='image'&&it.target){const img=el.querySelector('img');if(img)img.src=media_url(it.target,true);}
            else{const ifr=el.querySelector('iframe');if(ifr)ifr.src=it.type==='file'?media_url(it.target,true):it.target;}
          }
        }
      }
    }
  });
  if(ex){render_stage();if(lib_open)render_library();show_status('Скрыто по таймеру');}
},1000);
check_auth();load_state();
</script></body></html>
)html";

    return html;
}

#ifdef USE_MBEDTLS
struct tls_server_ctx {
    mbedtls_entropy_context entropy;
    mbedtls_ctr_drbg_context ctr_drbg;
    mbedtls_x509_crt srvcert;
    mbedtls_pk_context pkey;
    mbedtls_ssl_config conf;
    std::mutex rng_mtx;
    bool ready = false;

    tls_server_ctx() {
        mbedtls_entropy_init(&entropy);
        mbedtls_ctr_drbg_init(&ctr_drbg);
        mbedtls_x509_crt_init(&srvcert);
        mbedtls_pk_init(&pkey);
        mbedtls_ssl_config_init(&conf);
    }

    ~tls_server_ctx() {
        mbedtls_ssl_config_free(&conf);
        mbedtls_pk_free(&pkey);
        mbedtls_x509_crt_free(&srvcert);
        mbedtls_ctr_drbg_free(&ctr_drbg);
        mbedtls_entropy_free(&entropy);
    }

    static int rng_cb(void* ctx, unsigned char* out, size_t len) {
        auto* self = static_cast<tls_server_ctx*>(ctx);
        std::lock_guard<std::mutex> lock(self->rng_mtx);
        return mbedtls_ctr_drbg_random(&self->ctr_drbg, out, len);
    }

    bool generate_self_signed(const std::string& cert_path, const std::string& key_path) {
        mbedtls_pk_context tmp_key;
        mbedtls_x509write_cert crt;
        mbedtls_mpi serial;
        mbedtls_pk_init(&tmp_key);
        mbedtls_x509write_crt_init(&crt);
        mbedtls_mpi_init(&serial);

        bool ok = false;
        do {
            if (mbedtls_pk_setup(&tmp_key, mbedtls_pk_info_from_type(MBEDTLS_PK_ECKEY)) != 0) break;
            if (mbedtls_ecp_gen_key(MBEDTLS_ECP_DP_SECP256R1, mbedtls_pk_ec(tmp_key), rng_cb, this) != 0) break;

            mbedtls_x509write_crt_set_version(&crt, MBEDTLS_X509_CRT_VERSION_3);
            mbedtls_x509write_crt_set_md_alg(&crt, MBEDTLS_MD_SHA256);
            mbedtls_x509write_crt_set_subject_key(&crt, &tmp_key);
            mbedtls_x509write_crt_set_issuer_key(&crt, &tmp_key);
            if (mbedtls_x509write_crt_set_subject_name(&crt, "CN=MinimalCefWorkspace,O=FTL,C=RU") != 0) break;
            if (mbedtls_x509write_crt_set_issuer_name(&crt, "CN=MinimalCefWorkspace,O=FTL,C=RU") != 0) break;
            if (mbedtls_mpi_read_string(&serial, 10, "1") != 0) break;
            if (mbedtls_x509write_crt_set_serial(&crt, &serial) != 0) break;
            if (mbedtls_x509write_crt_set_validity(&crt, "20250101000000", "20351231235959") != 0) break;
            if (mbedtls_x509write_crt_set_basic_constraints(&crt, 0, -1) != 0) break;
            if (mbedtls_x509write_crt_set_subject_key_identifier(&crt) != 0) break;
            if (mbedtls_x509write_crt_set_authority_key_identifier(&crt) != 0) break;

            unsigned char cert_pem[4096] = {};
            unsigned char key_pem[4096] = {};
            if (mbedtls_x509write_crt_pem(&crt, cert_pem, sizeof(cert_pem), rng_cb, this) != 0) break;
            if (mbedtls_pk_write_key_pem(&tmp_key, key_pem, sizeof(key_pem)) != 0) break;

            std::ofstream cf(cert_path, std::ios::binary | std::ios::trunc);
            std::ofstream kf(key_path, std::ios::binary | std::ios::trunc);
            if (!cf.is_open() || !kf.is_open()) break;
            cf << reinterpret_cast<const char*>(cert_pem);
            kf << reinterpret_cast<const char*>(key_pem);
            cf.close();
            kf.close();
            ok = cf.good() && kf.good();
        } while (false);

        mbedtls_mpi_free(&serial);
        mbedtls_x509write_crt_free(&crt);
        mbedtls_pk_free(&tmp_key);
        return ok;
    }

    bool init(const std::string& base_dir) {
        const char* pers = "MinimalCefWorkspace_TLS";
        if (mbedtls_ctr_drbg_seed(&ctr_drbg, mbedtls_entropy_func, &entropy,
                                  reinterpret_cast<const unsigned char*>(pers), std::strlen(pers)) != 0) {
            log_event("ERROR", "TLS: ctr_drbg_seed failed");
            return false;
        }

        std::string cert_path = base_dir + "cert.pem";
        std::string key_path = base_dir + "key.pem";
        std::error_code ec;
        if (!fs::exists(cert_path, ec) || !fs::exists(key_path, ec)) {
            if (generate_self_signed(cert_path, key_path)) {
                log_event("INFO", "TLS: generated self-signed ECDSA cert.pem & key.pem");
            } else {
                log_event("ERROR", "TLS: failed to generate self-signed certificate");
                return false;
            }
        }

        if (mbedtls_x509_crt_parse_file(&srvcert, cert_path.c_str()) != 0) {
            log_event("ERROR", "TLS: failed to parse cert.pem");
            return false;
        }
        if (mbedtls_pk_parse_keyfile(&pkey, key_path.c_str(), nullptr) != 0) {
            log_event("ERROR", "TLS: failed to parse key.pem");
            return false;
        }
        if (mbedtls_ssl_config_defaults(&conf, MBEDTLS_SSL_IS_SERVER,
                                        MBEDTLS_SSL_TRANSPORT_STREAM, MBEDTLS_SSL_PRESET_DEFAULT) != 0) {
            log_event("ERROR", "TLS: ssl_config_defaults failed");
            return false;
        }
        mbedtls_ssl_conf_rng(&conf, rng_cb, this);
        mbedtls_ssl_conf_ca_chain(&conf, srvcert.next, nullptr);
        if (mbedtls_ssl_conf_own_cert(&conf, &srvcert, &pkey) != 0) {
            log_event("ERROR", "TLS: ssl_conf_own_cert failed");
            return false;
        }
        mbedtls_ssl_conf_min_version(&conf, MBEDTLS_SSL_MAJOR_VERSION_3, MBEDTLS_SSL_MINOR_VERSION_3);
        ready = true;
        return true;
    }
};

static int tls_bio_send(void* ctx, const unsigned char* buf, size_t len) {
    sock_t fd = *static_cast<sock_t*>(ctx);
#ifdef _WIN32
    int n = send(fd, reinterpret_cast<const char*>(buf), static_cast<int>(len), 0);
#else
    int n = static_cast<int>(send(fd, reinterpret_cast<const char*>(buf), len, MSG_NOSIGNAL));
#endif
    if (n < 0) return MBEDTLS_ERR_NET_SEND_FAILED;
    return n;
}

static int tls_bio_recv(void* ctx, unsigned char* buf, size_t len) {
    sock_t fd = *static_cast<sock_t*>(ctx);
    int n = static_cast<int>(recv(fd, reinterpret_cast<char*>(buf), static_cast<int>(len), 0));
    if (n < 0) return MBEDTLS_ERR_NET_RECV_FAILED;
    if (n == 0) return MBEDTLS_ERR_SSL_PEER_CLOSE_NOTIFY;
    return n;
}
#else
struct tls_server_ctx {
    bool ready = false;
};
#endif

static bool raw_send_all(sock_t fd, const char* data, size_t len) {
    size_t sent = 0;
    while (sent < len) {
#ifdef _WIN32
        int n = send(fd, data + sent, static_cast<int>(std::min<size_t>(len - sent, 65536)), 0);
#else
        int n = static_cast<int>(send(fd, data + sent, std::min<size_t>(len - sent, 65536), MSG_NOSIGNAL));
#endif
        if (n <= 0) return false;
        sent += static_cast<size_t>(n);
    }
    return true;
}

static std::atomic<int> g_active_http_workers{0};

static void handle_http_client(sock_t cli, std::string base_dir, std::shared_ptr<tls_server_ctx> tls_ctx) {
    struct worker_guard {
        sock_t s;
        ~worker_guard() { CLOSE_SOCK(s); --g_active_http_workers; }
    } guard{cli};

#ifdef _WIN32
    DWORD io_to = 10000;
    setsockopt(cli, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&io_to), sizeof(io_to));
    setsockopt(cli, SOL_SOCKET, SO_SNDTIMEO, reinterpret_cast<const char*>(&io_to), sizeof(io_to));
#else
    timeval tv{10, 0};
    setsockopt(cli, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(cli, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
#endif

    bool using_tls = false;
#ifdef USE_MBEDTLS
    mbedtls_ssl_context ssl;
    bool ssl_inited = false;
    struct ssl_guard {
        mbedtls_ssl_context* s;
        bool* inited;
        bool* active;
        ~ssl_guard() {
            if (*active) mbedtls_ssl_close_notify(s);
            if (*inited) mbedtls_ssl_free(s);
        }
    } sguard{&ssl, &ssl_inited, &using_tls};

    if (tls_ctx && tls_ctx->ready) {
        char first_byte = 0;
        int pn = static_cast<int>(recv(cli, &first_byte, 1, MSG_PEEK));
        if (pn <= 0) return;

        if (static_cast<unsigned char>(first_byte) == 0x16) {
            mbedtls_ssl_init(&ssl);
            ssl_inited = true;
            if (mbedtls_ssl_setup(&ssl, &tls_ctx->conf) != 0) return;
            mbedtls_ssl_set_bio(&ssl, &cli, tls_bio_send, tls_bio_recv, nullptr);
            int hret = 0;
            while ((hret = mbedtls_ssl_handshake(&ssl)) != 0) {
                if (hret != MBEDTLS_ERR_SSL_WANT_READ && hret != MBEDTLS_ERR_SSL_WANT_WRITE) return;
            }
            using_tls = true;
        } else {
            // Plain HTTP request arriving on HTTPS-enabled port -> 301 redirect to https://
            std::string preq;
            char pbuf[4096];
            size_t pe = std::string::npos;
            while (pe == std::string::npos && preq.size() < 16384) {
                int n = static_cast<int>(recv(cli, pbuf, sizeof(pbuf), 0));
                if (n <= 0) break;
                preq.append(pbuf, n);
                pe = preq.find("\r\n\r\n");
            }
            std::string path = "/";
            size_t sp1 = preq.find(' ');
            if (sp1 != std::string::npos) {
                size_t sp2 = preq.find(' ', sp1 + 1);
                if (sp2 != std::string::npos && sp2 > sp1 + 1) path = preq.substr(sp1 + 1, sp2 - sp1 - 1);
            }
            std::string low = preq;
            std::transform(low.begin(), low.end(), low.begin(),
                           [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
            std::string host;
            size_t hpos = low.find("\r\nhost:");
            if (hpos != std::string::npos) {
                size_t hs = hpos + 7;
                size_t he = preq.find("\r\n", hs);
                host = trim_str(preq.substr(hs, he == std::string::npos ? std::string::npos : he - hs));
            }
            if (!host.empty()) {
                std::string redir = "HTTP/1.1 301 Moved Permanently\r\nLocation: https://" + host + path +
                                    "\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
                raw_send_all(cli, redir.data(), redir.size());
            }
            return;
        }
    }
#endif

    auto conn_read = [&](char* dst, size_t cap) -> int {
#ifdef USE_MBEDTLS
        if (using_tls) {
            int r = 0;
            do {
                r = mbedtls_ssl_read(&ssl, reinterpret_cast<unsigned char*>(dst), cap);
            } while (r == MBEDTLS_ERR_SSL_WANT_READ || r == MBEDTLS_ERR_SSL_WANT_WRITE);
            return (r > 0) ? r : 0;
        }
#endif
        int r = static_cast<int>(recv(cli, dst, static_cast<int>(cap), 0));
        return (r > 0) ? r : 0;
    };

    auto conn_write_all = [&](const char* data, size_t len) -> bool {
#ifdef USE_MBEDTLS
        if (using_tls) {
            size_t sent = 0;
            while (sent < len) {
                int w = mbedtls_ssl_write(&ssl, reinterpret_cast<const unsigned char*>(data + sent),
                                          std::min<size_t>(len - sent, 16384));
                if (w == MBEDTLS_ERR_SSL_WANT_READ || w == MBEDTLS_ERR_SSL_WANT_WRITE) continue;
                if (w <= 0) return false;
                sent += static_cast<size_t>(w);
            }
            return true;
        }
#endif
        return raw_send_all(cli, data, len);
    };

    std::string req;
    char buf[8192];
    size_t hdr_end = std::string::npos;
    while (hdr_end == std::string::npos) {
        int n = conn_read(buf, sizeof(buf));
        if (n <= 0) break;
        req.append(buf, n);
        hdr_end = req.find("\r\n\r\n");
        if (req.size() > 65536) break;
    }
    if (req.empty()) return;

    std::string hdrs;
    if (hdr_end != std::string::npos) {
        hdrs = req.substr(0, hdr_end);
        std::string low = hdrs;
        std::transform(low.begin(), low.end(), low.begin(),
                       [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        size_t cl_pos = low.find("content-length:");
        if (cl_pos != std::string::npos) {
            size_t clen = static_cast<size_t>(std::strtoull(hdrs.c_str() + cl_pos + 15, nullptr, 10));
            if (clen <= 64u * 1024u * 1024u) {
                req.reserve(hdr_end + 4 + clen);
                while (req.size() - (hdr_end + 4) < clen) {
                    int m = conn_read(buf, sizeof(buf));
                    if (m <= 0) break;
                    req.append(buf, m);
                }
            }
        }
    }

    std::string cookie_tail = using_tls ? "; Path=/; HttpOnly; SameSite=Lax; Secure\r\n"
                                        : "; Path=/; HttpOnly; SameSite=Lax\r\n";

    std::string status = "200 OK", ctype = "text/html; charset=utf-8", extra_headers, body;
    if (req.rfind("GET /api/auth", 0) == 0) {
        ctype = "application/json; charset=utf-8";
        bool authed = is_request_authed(hdrs);
        std::string u;
        bool enabled = false;
        { std::lock_guard<std::mutex> lock(state_mtx); u = global_cfg.auth_user; enabled = !global_cfg.auth_pass.empty(); }
        if (authed) {
            body = std::string("{\"authenticated\":true,\"user\":\"") + escape_json(u) +
                   "\",\"auth_enabled\":" + (enabled ? "true}" : "false}");
        } else {
            body = "{\"authenticated\":false,\"auth_enabled\":true}";
        }
    } else if (req.rfind("POST /api/login", 0) == 0 && hdr_end != std::string::npos) {
        std::stringstream ss(req.substr(hdr_end + 4));
        std::string line, u, p;
        while (std::getline(ss, line)) {
            while (!line.empty() && (line.back() == '\r' || line.back() == '\n')) line.pop_back();
            if (line.rfind("user=", 0) == 0) u = url_decode(line.substr(5));
            else if (line.rfind("pass=", 0) == 0) p = url_decode(line.substr(5));
        }
        bool ok = false;
        { std::lock_guard<std::mutex> lock(state_mtx); ok = global_cfg.auth_pass.empty() || (u == global_cfg.auth_user && p == global_cfg.auth_pass); }
        ctype = "application/json; charset=utf-8";
        if (ok) {
            std::string tok = generate_session_token();
            { std::lock_guard<std::mutex> lock(auth_mtx); active_sessions.insert(tok); }
            extra_headers = "Set-Cookie: sid=" + tok + cookie_tail;
            body = "{\"ok\":true}";
            log_event("INFO", "Web login succeeded for user: " + u);
        } else {
            status = "401 Unauthorized";
            body = "{\"ok\":false}";
            log_event("WARN", "Web login failed for user: " + u);
        }
    } else if (req.rfind("POST /api/logout", 0) == 0) {
        std::string sid = extract_session_cookie(hdrs);
        if (!sid.empty()) { std::lock_guard<std::mutex> lock(auth_mtx); active_sessions.erase(sid); }
        extra_headers = "Set-Cookie: sid=; Max-Age=0" + cookie_tail;
        ctype = "application/json; charset=utf-8";
        body = "{\"ok\":true}";
        log_event("INFO", "Web session logged out");
    } else if (req.rfind("GET /api/state", 0) == 0) {
        ctype = "application/json; charset=utf-8";
        std::lock_guard<std::mutex> lock(state_mtx);
        sweep_expired_locked(base_dir);
        body = serialize_state_json(global_cfg);
    } else if (req.rfind("GET /api/files", 0) == 0) {
        ctype = "application/json; charset=utf-8";
        if (!is_request_authed(hdrs)) { status = "401 Unauthorized"; body = "{\"error\":\"unauthorized\"}"; }
        else body = serialize_files_json(base_dir);
    } else if (req.rfind("GET /api/update/status", 0) == 0) {
        ctype = "application/json; charset=utf-8";
        if (!is_request_authed(hdrs)) { status = "401 Unauthorized"; body = "{\"error\":\"unauthorized\"}"; }
        else {
            std::lock_guard<std::mutex> lock(state_mtx);
            body = serialize_update_status_json();
        }
    } else if (req.rfind("POST /api/update/check", 0) == 0) {
        ctype = "application/json; charset=utf-8";
        if (!is_request_authed(hdrs)) { status = "401 Unauthorized"; body = "{\"error\":\"unauthorized\"}"; }
        else {
            std::string new_url;
            if (hdr_end != std::string::npos) {
                std::string pl = req.substr(hdr_end + 4);
                if (pl.rfind("update_url=", 0) == 0) {
                    new_url = trim_str(url_decode(pl.substr(11)));
                }
            }
            {
                std::lock_guard<std::mutex> lock(state_mtx);
                if (!new_url.empty() && new_url != global_cfg.update_url) {
                    global_cfg.update_url = new_url;
                    save_config(base_dir, global_cfg);
                }
                g_upd.state = "checking";
                g_upd.message = "Проверка обновлений...";
                update_check_requested = true;
            }
            body = "{\"ok\":true}";
        }
    } else if (req.rfind("POST /api/update/install", 0) == 0) {
        ctype = "application/json; charset=utf-8";
        if (!is_request_authed(hdrs)) { status = "401 Unauthorized"; body = "{\"error\":\"unauthorized\"}"; }
        else {
            bool can_go = false;
            {
                std::lock_guard<std::mutex> lock(state_mtx);
                if (!g_upd.download_url.empty() && g_upd.state != "downloading" && g_upd.state != "applying") {
                    g_upd.state = "downloading";
                    g_upd.message = "Скачивание новой версии...";
                    update_install_requested = true;
                    can_go = true;
                }
            }
            if (can_go) body = "{\"ok\":true}";
            else { status = "400 Bad Request"; body = "{\"ok\":false,\"error\":\"Нет готового обновления\"}"; }
        }
    } else if (req.rfind("POST /api/update/upload", 0) == 0 && hdr_end != std::string::npos) {
        ctype = "application/json; charset=utf-8";
        if (!is_request_authed(hdrs)) { status = "401 Unauthorized"; body = "{\"error\":\"unauthorized\"}"; }
        else {
            const auto* bin = reinterpret_cast<const unsigned char*>(req.data() + hdr_end + 4);
            size_t blen = req.size() - (hdr_end + 4);
            if (!is_valid_binary_payload(bin, blen)) {
                status = "400 Bad Request";
                body = "{\"ok\":false,\"error\":\"Некорректный исполняемый файл\"}";
                log_event("WARN", "Rejected invalid manual update binary (" + std::to_string(blen) + " bytes)");
            } else {
#ifdef _WIN32
                std::string staged = base_dir + "MinimalCefWorkspace.new.exe";
#else
                std::string staged = base_dir + "MinimalCefWorkspace.new";
#endif
                std::ofstream out(staged, std::ios::binary | std::ios::trunc);
                out.write(reinterpret_cast<const char*>(bin), static_cast<std::streamsize>(blen));
                out.close();
                if (!out) {
                    status = "500 Internal Server Error";
                    body = "{\"ok\":false,\"error\":\"Не удалось записать файл на диск\"}";
                } else {
                    {
                        std::lock_guard<std::mutex> lock(state_mtx);
                        g_staged_update_path = staged;
                        g_upd.state = "applying";
                        g_upd.message = "Применение обновления...";
                        update_apply_staged_requested = true;
                    }
                    log_event("INFO", "Manual update uploaded (" + std::to_string(blen) + " bytes), restarting...");
                    body = "{\"ok\":true}";
                }
            }
        }
    } else if (req.rfind("POST /api/logs/clear", 0) == 0) {
        ctype = "application/json; charset=utf-8";
        if (!is_request_authed(hdrs)) { status = "401 Unauthorized"; body = "{\"error\":\"unauthorized\"}"; }
        else { clear_log_file(base_dir); body = "{\"ok\":true}"; }
    } else if (req.rfind("GET /api/logs", 0) == 0) {
        if (!is_request_authed(hdrs)) {
            status = "401 Unauthorized";
            ctype = "application/json; charset=utf-8";
            body = "{\"error\":\"unauthorized\"}";
        } else {
            std::string fl = req.substr(0, req.find("\r\n"));
            bool dl = (fl.find("download=1") != std::string::npos);
            ctype = "text/plain; charset=utf-8";
            extra_headers = "Cache-Control: no-store\r\n";
            if (dl) {
                extra_headers += "Content-Disposition: attachment; filename=\"panel.log\"\r\n";
                body = read_log_file(base_dir, 0);
            } else {
                body = read_log_file(base_dir, 65536);
            }
        }
    } else if (req.rfind("POST /api/delete_file", 0) == 0 && hdr_end != std::string::npos) {
        ctype = "application/json; charset=utf-8";
        if (!is_request_authed(hdrs)) { status = "401 Unauthorized"; body = "{\"error\":\"unauthorized\"}"; }
        else {
            std::string pl = req.substr(hdr_end + 4), rel;
            if (pl.rfind("path=", 0) == 0) {
                rel = url_decode(pl.substr(5));
                while (!rel.empty() && (rel.back() == '\r' || rel.back() == '\n')) rel.pop_back();
            }
            for (char& c : rel) if (c == '\\') c = '/';
            bool del = false;
            if (rel.rfind("uploads/", 0) == 0 && rel.find("..") == std::string::npos) {
                std::error_code ec;
                del = fs::remove(resolve_path(base_dir, rel), ec);
                if (del) log_event("INFO", "Deleted file from server: " + rel);
            }
            body = std::string("{\"ok\":true,\"deleted\":") + (del ? "true}" : "false}");
        }
    } else if (req.rfind("POST /api/upload", 0) == 0 && hdr_end != std::string::npos) {
        ctype = "application/json; charset=utf-8";
        if (!is_request_authed(hdrs)) { status = "401 Unauthorized"; body = "{\"error\":\"unauthorized\"}"; }
        else {
            std::string fl = req.substr(0, req.find("\r\n")), fname = "upload.bin";
            size_t npos = fl.find("name=");
            if (npos != std::string::npos) {
                size_t endp = fl.find_first_of(" &", npos + 5);
                fname = sanitize_filename(base_dir, url_decode(fl.substr(npos + 5, endp - (npos + 5))));
            }
            std::error_code ec;
            fs::create_directories(base_dir + "uploads", ec);
            std::string rel = "uploads/" + fname;
            size_t fbytes = req.size() - (hdr_end + 4);
            std::ofstream out(base_dir + rel, std::ios::binary);
            out.write(req.data() + hdr_end + 4, static_cast<std::streamsize>(fbytes));
            out.close();
            log_event("INFO", "Uploaded file: " + rel + " (" + std::to_string(fbytes) + " bytes)");
            body = "{\"path\":\"" + escape_json(rel) + "\"}";
        }
    } else if (req.rfind("GET /media/", 0) == 0) {
        std::string raw_path = req.substr(11, req.find(' ', 11) - 11);
        size_t qpos = raw_path.find('?');
        if (qpos != std::string::npos) raw_path = raw_path.substr(0, qpos);
        std::string rel = url_decode(raw_path);
        if (rel.find("..") != std::string::npos) { status = "403 Forbidden"; body = "Forbidden"; }
        else {
            std::ifstream in(resolve_path(base_dir, rel), std::ios::binary);
            if (in.is_open()) {
                std::ostringstream ss; ss << in.rdbuf(); body = ss.str();
                ctype = guess_mime(rel);
                extra_headers = "Cache-Control: no-store, no-cache, must-revalidate\r\nPragma: no-cache\r\n";
            } else { status = "404 Not Found"; body = "Not Found"; }
        }
    } else if (req.rfind("POST /api/apply", 0) == 0 && hdr_end != std::string::npos) {
        ctype = "application/json; charset=utf-8";
        if (!is_request_authed(hdrs)) { status = "401 Unauthorized"; body = "{\"error\":\"unauthorized\"}"; }
        else {
            std::stringstream ss(req.substr(hdr_end + 4));
            std::string line;
            app_settings next_cfg;
            { std::lock_guard<std::mutex> lock(state_mtx); next_cfg = global_cfg; next_cfg.items.clear(); }
            while (std::getline(ss, line)) {
                while (!line.empty() && (line.back() == '\r' || line.back() == '\n')) line.pop_back();
                size_t eq = line.find('=');
                if (eq == std::string::npos) continue;
                std::string k = line.substr(0, eq), v = line.substr(eq + 1);
                if (k == "width") next_cfg.width = std::max(640, std::atoi(v.c_str()));
                else if (k == "height") next_cfg.height = std::max(480, std::atoi(v.c_str()));
                else if (k == "auto_size") next_cfg.auto_size = (std::atoi(v.c_str()) != 0);
                else if (k == "background") next_cfg.background = trim_str(url_decode(v));
                else if (k == "heartbeat_url") next_cfg.heartbeat_url = trim_str(url_decode(v));
                else if (k == "heartbeat_sec") next_cfg.heartbeat_sec = std::clamp(std::atoi(v.c_str()), 0, 86400);
                else if (k == "update_url") next_cfg.update_url = trim_str(url_decode(v));
                else if (k == "item") {
                    std::vector<std::string> pts;
                    for (size_t st = 0;;) {
                        size_t pos = v.find('|', st);
                        if (pos == std::string::npos) { pts.push_back(v.substr(st)); break; }
                        pts.push_back(v.substr(st, pos - st));
                        st = pos + 1;
                    }
                    if (pts.size() >= 6) {
                        item_spec it;
                        it.type = pts[0];
                        it.x = std::atoi(pts[1].c_str()); it.y = std::atoi(pts[2].c_str());
                        it.w = std::max(16, std::atoi(pts[3].c_str())); it.h = std::max(16, std::atoi(pts[4].c_str()));
                        it.target = trim_str(url_decode(pts[5]));
                        if (pts.size() >= 7 && !pts[6].empty()) it.schedule_mode = pts[6];
                        if (pts.size() >= 8) it.start_dt = url_decode(pts[7]);
                        if (pts.size() >= 9) it.end_dt = url_decode(pts[8]);
                        if (pts.size() >= 10) it.refresh_sec = std::max(0, std::atoi(pts[9].c_str()));
                        if (pts.size() >= 11) it.z = std::atoi(pts[10].c_str());
                        if (pts.size() >= 12) it.hidden = (std::atoi(pts[11].c_str()) != 0);
                        next_cfg.items.push_back(it);
                    }
                }
            }
            size_t cnt = next_cfg.items.size();
            {
                std::lock_guard<std::mutex> lock(state_mtx);
                if (next_cfg.auto_size && g_screen_w >= 640 && g_screen_h >= 480) {
                    next_cfg.width = g_screen_w;
                    next_cfg.height = g_screen_h;
                }
                bool hb_changed = (next_cfg.heartbeat_url != global_cfg.heartbeat_url ||
                                   next_cfg.heartbeat_sec != global_cfg.heartbeat_sec);
                global_cfg = next_cfg;
                save_config(base_dir, global_cfg);
                reload_requested = true;
                if (hb_changed && !global_cfg.heartbeat_url.empty() && global_cfg.heartbeat_sec > 0)
                    heartbeat_now_requested = true;
            }
            log_event("INFO", "Config applied via web UI (items=" + std::to_string(cnt) + ")");
            body = "{\"ok\":true}";
        }
    } else if (req.rfind("POST /api/settings", 0) == 0 && hdr_end != std::string::npos) {
        ctype = "application/json; charset=utf-8";
        if (!is_request_authed(hdrs)) { status = "401 Unauthorized"; body = "{\"error\":\"unauthorized\"}"; }
        else {
            std::stringstream ss(req.substr(hdr_end + 4));
            std::string line, new_u, new_p, new_hb_url, new_upd_url;
            bool has_u = false, has_p = false, disable_auth = false;
            bool has_hb_url = false, has_hb_sec = false, has_upd_url = false;
            int new_hb_sec = 0;
            while (std::getline(ss, line)) {
                while (!line.empty() && (line.back() == '\r' || line.back() == '\n')) line.pop_back();
                size_t eq = line.find('=');
                if (eq == std::string::npos) continue;
                std::string k = line.substr(0, eq), v = line.substr(eq + 1);
                if (k == "auth_user") { new_u = trim_str(url_decode(v)); has_u = true; }
                else if (k == "auth_pass") { new_p = url_decode(v); has_p = true; }
                else if (k == "disable_auth") { disable_auth = (std::atoi(v.c_str()) != 0); }
                else if (k == "heartbeat_url") { new_hb_url = trim_str(url_decode(v)); has_hb_url = true; }
                else if (k == "heartbeat_sec") { new_hb_sec = std::clamp(std::atoi(v.c_str()), 0, 86400); has_hb_sec = true; }
                else if (k == "update_url") { new_upd_url = trim_str(url_decode(v)); has_upd_url = true; }
            }
            bool auth_changed = false;
            std::string err_msg;
            {
                std::lock_guard<std::mutex> lock(state_mtx);
                if (disable_auth) {
                    if (!global_cfg.auth_pass.empty()) { global_cfg.auth_pass.clear(); auth_changed = true; }
                    if (has_u && !new_u.empty()) global_cfg.auth_user = new_u;
                } else {
                    if (has_u) {
                        if (new_u.empty()) err_msg = "Логин не может быть пустым";
                        else if (new_u != global_cfg.auth_user) { global_cfg.auth_user = new_u; auth_changed = true; }
                    }
                    if (err_msg.empty()) {
                        if (has_p && !new_p.empty()) { global_cfg.auth_pass = new_p; auth_changed = true; }
                        else if (global_cfg.auth_pass.empty()) err_msg = "Введите пароль для включения авторизации";
                    }
                }
                if (err_msg.empty()) {
                    bool hb_changed = false;
                    if (has_hb_url && new_hb_url != global_cfg.heartbeat_url) { global_cfg.heartbeat_url = new_hb_url; hb_changed = true; }
                    if (has_hb_sec && new_hb_sec != global_cfg.heartbeat_sec) { global_cfg.heartbeat_sec = new_hb_sec; hb_changed = true; }
                    if (has_upd_url) global_cfg.update_url = new_upd_url;
                    save_config(base_dir, global_cfg);
                    if (hb_changed && !global_cfg.heartbeat_url.empty() && global_cfg.heartbeat_sec > 0)
                        heartbeat_now_requested = true;
                }
            }
            if (!err_msg.empty()) {
                status = "400 Bad Request";
                body = "{\"ok\":false,\"error\":\"" + escape_json(err_msg) + "\"}";
            } else {
                if (auth_changed) {
                    std::string cur_sid = extract_session_cookie(hdrs);
                    std::string new_sid = cur_sid.empty() ? generate_session_token() : cur_sid;
                    { std::lock_guard<std::mutex> lock(auth_mtx); active_sessions.clear(); active_sessions.insert(new_sid); }
                    if (cur_sid.empty()) extra_headers = "Set-Cookie: sid=" + new_sid + cookie_tail;
                    log_event("WARN", disable_auth ? "Auth disabled via web UI" : "Auth credentials updated via web UI");
                } else {
                    log_event("INFO", "Settings saved via web UI");
                }
                body = "{\"ok\":true}";
            }
        }
    } else if (req.rfind("POST /api/reboot", 0) == 0) {
        ctype = "application/json; charset=utf-8";
        if (!is_request_authed(hdrs)) { status = "401 Unauthorized"; body = "{\"error\":\"unauthorized\"}"; }
        else {
            log_event("WARN", "PC reboot requested via web UI");
            body = "{\"ok\":true}";
            std::thread([]() {
                std::this_thread::sleep_for(std::chrono::milliseconds(500));
#ifdef _WIN32
                std::system("shutdown /r /t 0 /f");
#else
                std::system("systemctl reboot || reboot");
#endif
            }).detach();
        }
    } else {
        body = get_admin_html();
    }

    std::ostringstream resp;
    resp << "HTTP/1.1 " << status << "\r\nContent-Type: " << ctype << "\r\n" << extra_headers
         << "Content-Length: " << body.size() << "\r\nConnection: close\r\n\r\n";
    std::string hdr_out = resp.str();
    if (conn_write_all(hdr_out.data(), hdr_out.size()) && !body.empty()) {
        conn_write_all(body.data(), body.size());
    }
}

void http_server_loop(int port, std::string base_dir) {
#ifdef _WIN32
    WSADATA wsa;
    WSAStartup(MAKEWORD(2, 2), &wsa);
#else
    std::signal(SIGPIPE, SIG_IGN);
#endif
    auto tls_ctx = std::make_shared<tls_server_ctx>();
#ifdef USE_MBEDTLS
    bool want_https = true;
    { std::lock_guard<std::mutex> lock(state_mtx); want_https = global_cfg.https_enabled; }
    if (want_https) {
        if (!tls_ctx->init(base_dir)) {
            log_event("WARN", "TLS init failed, falling back to plain HTTP");
        }
    } else {
        log_event("INFO", "HTTPS disabled in config.ini (plain HTTP mode)");
    }
#else
    log_event("WARN", "Built without USE_MBEDTLS (plain HTTP mode)");
#endif

    sock_t srv = socket(AF_INET, SOCK_STREAM, 0);
    if (srv == INVALID_SOCK) { log_event("ERROR", "HTTP socket() failed"); return; }
    int opt = 1;
#ifdef _WIN32
    setsockopt(srv, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, reinterpret_cast<const char*>(&opt), sizeof(opt));
#else
    setsockopt(srv, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char*>(&opt), sizeof(opt));
#endif
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    addr.sin_port = htons(static_cast<uint16_t>(port));
    if (bind(srv, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) < 0) {
        log_event("ERROR", "HTTP bind() failed on port " + std::to_string(port));
        CLOSE_SOCK(srv);
        return;
    }
    listen(srv, 32);
    g_srv_sock.store(srv);
    log_event("INFO", std::string(tls_ctx->ready ? "HTTPS (TLS 1.2 + HTTP->HTTPS redirect)" : "HTTP") +
                      " server listening on port " + std::to_string(port));

    while (server_running) {
        sock_t cli = accept(srv, nullptr, nullptr);
        if (cli == INVALID_SOCK) continue;
        if (g_active_http_workers.load() >= 32) {
            CLOSE_SOCK(cli);
            continue;
        }
        ++g_active_http_workers;
        std::thread(handle_http_client, cli, base_dir, tls_ctx).detach();
    }

    sock_t old_srv = g_srv_sock.exchange(INVALID_SOCK);
    if (old_srv != INVALID_SOCK) CLOSE_SOCK(old_srv);
    log_event("INFO", "Web server stopped");
}

class mem_fetch_client : public CefURLRequestClient {
public:
    using done_cb_t = std::function<void(bool ok, int http_status, int err_code, std::vector<unsigned char>&& data)>;
    std::vector<unsigned char> m_data;
    size_t m_max_bytes;
    done_cb_t m_cb;

    mem_fetch_client(done_cb_t cb, size_t max_bytes) : m_max_bytes(max_bytes), m_cb(std::move(cb)) {}

    void OnRequestComplete(CefRefPtr<CefURLRequest> request) override {
        bool ok = (request->GetRequestStatus() == UR_SUCCESS);
        CefRefPtr<CefResponse> resp = request->GetResponse();
        int http_status = resp ? resp->GetStatus() : 0;
        int err_code = static_cast<int>(request->GetRequestError());
        if (!g_shutting_down && m_cb) {
            auto cb = std::move(m_cb);
            cb(ok, http_status, err_code, std::move(m_data));
        }
    }
    void OnUploadProgress(CefRefPtr<CefURLRequest>, int64_t, int64_t) override {}
    void OnDownloadProgress(CefRefPtr<CefURLRequest>, int64_t, int64_t) override {}
    void OnDownloadData(CefRefPtr<CefURLRequest>, const void* data, size_t len) override {
        if (!data || len == 0 || m_data.size() + len > m_max_bytes) return;
        const auto* b = static_cast<const unsigned char*>(data);
        m_data.insert(m_data.end(), b, b + len);
    }
    bool GetAuthCredentials(bool, const CefString&, int, const CefString&, const CefString&,
                            CefRefPtr<CefAuthCallback>) override { return false; }

    IMPLEMENT_REFCOUNTING(mem_fetch_client);
};

void start_url_fetch(const std::string& url, bool skip_cache, bool bust_query,
                     mem_fetch_client::done_cb_t cb, size_t max_bytes = 32u * 1024u * 1024u,
                     bool github_headers = false) {
    if (g_shutting_down || url.empty()) return;
    std::string final_url = bust_query ? add_cache_buster(url) : url;
    CefRefPtr<CefRequest> req = CefRequest::Create();
    req->SetURL(final_url);
    req->SetMethod("GET");
    CefRequest::HeaderMap hmap;
    req->GetHeaderMap(hmap);
    if (skip_cache) {
        req->SetFlags(UR_FLAG_SKIP_CACHE);
        hmap.insert(std::make_pair("Cache-Control", "no-cache, no-store, must-revalidate"));
        hmap.insert(std::make_pair("Pragma", "no-cache"));
    }
    if (github_headers) {
        hmap.insert(std::make_pair("User-Agent", std::string("MinimalCefWorkspace/") + APP_VERSION));
        hmap.insert(std::make_pair("Accept", "application/vnd.github+json, application/json, */*"));
    }
    if (!hmap.empty()) req->SetHeaderMap(hmap);

    CefRefPtr<mem_fetch_client> client = new mem_fetch_client(
        [cb = std::move(cb)](bool ok, int st, int ec, std::vector<unsigned char>&& data) mutable {
            if (cb) cb(ok, st, ec, std::move(data));
            g_active_fetches.erase(
                std::remove_if(g_active_fetches.begin(), g_active_fetches.end(),
                               [](const CefRefPtr<CefURLRequest>& r) {
                                   return !r || r->GetRequestStatus() != UR_IO_PENDING;
                               }),
                g_active_fetches.end());
        }, max_bytes);
    CefRefPtr<CefURLRequest> ureq = CefURLRequest::Create(req, client, nullptr);
    if (ureq && ureq->GetRequestStatus() == UR_IO_PENDING) g_active_fetches.push_back(ureq);
}

void rgba_to_bgra(unsigned char* data, size_t pixel_count) {
    for (size_t i = 0; i < pixel_count; ++i) std::swap(data[i * 4 + 0], data[i * 4 + 2]);
}

SDL_Texture* create_bgra_texture(SDL_Renderer* renderer, const unsigned char* bgra, int w, int h, bool streaming) {
    if (!renderer || w <= 0 || h <= 0) return nullptr;
    SDL_Texture* tex = SDL_CreateTexture(
        renderer, SDL_PIXELFORMAT_ARGB8888,
        streaming ? SDL_TEXTUREACCESS_STREAMING : SDL_TEXTUREACCESS_STATIC, w, h);
    if (!tex) return nullptr;
    SDL_SetTextureBlendMode(tex, SDL_BLENDMODE_BLEND);
    if (bgra) SDL_UpdateTexture(tex, nullptr, bgra, w * 4);
    return tex;
}

SDL_Texture* create_gpu_safe_texture(SDL_Renderer* renderer, unsigned char* rgba_pixels, int w, int h) {
    if (!renderer || !rgba_pixels || w <= 0 || h <= 0) return nullptr;
    rgba_to_bgra(rgba_pixels, static_cast<size_t>(w) * static_cast<size_t>(h));

    SDL_RendererInfo rinfo{};
    int max_w = 0, max_h = 0;
    if (SDL_GetRendererInfo(renderer, &rinfo) == 0) {
        max_w = rinfo.max_texture_width;
        max_h = rinfo.max_texture_height;
    }

    if ((max_w > 0 && w > max_w) || (max_h > 0 && h > max_h)) {
        double scale = 1.0;
        if (max_w > 0 && w > max_w) scale = std::min(scale, static_cast<double>(max_w) / w);
        if (max_h > 0 && h > max_h) scale = std::min(scale, static_cast<double>(max_h) / h);
        int nw = std::max(1, static_cast<int>(w * scale));
        int nh = std::max(1, static_cast<int>(h * scale));
        std::vector<unsigned char> scaled(static_cast<size_t>(nw) * static_cast<size_t>(nh) * 4);
        for (int y = 0; y < nh; ++y) {
            int sy = std::min(h - 1, y * h / nh);
            for (int x = 0; x < nw; ++x) {
                int sx = std::min(w - 1, x * w / nw);
                std::memcpy(&scaled[(static_cast<size_t>(y) * nw + x) * 4],
                            &rgba_pixels[(static_cast<size_t>(sy) * w + sx) * 4], 4);
            }
        }
        return create_bgra_texture(renderer, scaled.data(), nw, nh, false);
    }
    return create_bgra_texture(renderer, rgba_pixels, w, h, false);
}

SDL_Texture* load_image_texture(SDL_Renderer* renderer, const std::string& full_path) {
    int w = 0, h = 0, ch = 0;
    unsigned char* data = stbi_load(full_path.c_str(), &w, &h, &ch, 4);
    if (!data || w <= 0 || h <= 0) { if (data) stbi_image_free(data); return nullptr; }
    SDL_Texture* tex = create_gpu_safe_texture(renderer, data, w, h);
    stbi_image_free(data);
    return tex;
}

SDL_Texture* load_image_texture_from_mem(SDL_Renderer* renderer, const unsigned char* raw, size_t len) {
    if (!renderer || !raw || len == 0) return nullptr;
    int w = 0, h = 0, ch = 0;
    unsigned char* data = stbi_load_from_memory(raw, static_cast<int>(len), &w, &h, &ch, 4);
    if (!data || w <= 0 || h <= 0) { if (data) stbi_image_free(data); return nullptr; }
    SDL_Texture* tex = create_gpu_safe_texture(renderer, data, w, h);
    stbi_image_free(data);
    return tex;
}

SDL_Texture* create_fallback_bg(SDL_Renderer* renderer) {
    std::vector<unsigned char> buf(64 * 64 * 4);
    for (int i = 0; i < 64 * 64; ++i) {
        buf[i * 4 + 0] = 48; buf[i * 4 + 1] = 40; buf[i * 4 + 2] = 36; buf[i * 4 + 3] = 255;
    }
    return create_bgra_texture(renderer, buf.data(), 64, 64, false);
}

SDL_Texture* load_background_local(SDL_Renderer* renderer, const std::string& dir, const std::string& preferred, std::string& loaded_name) {
    std::vector<std::string> names;
    if (!preferred.empty() && !is_http_url(preferred)) names.push_back(preferred);
    names.insert(names.end(), {"background.png", "background.jpg", "background.jpeg", "background.bmp"});
    for (const auto& name : names) {
        if (SDL_Texture* tex = load_image_texture(renderer, resolve_path(dir, name))) {
            loaded_name = name;
            return tex;
        }
    }
    loaded_name = "(fallback solid)";
    return create_fallback_bg(renderer);
}

class app_config : public CefApp {
public:
    void OnBeforeCommandLineProcessing(const CefString&, CefRefPtr<CefCommandLine> cmd) override {
        cmd->AppendSwitchWithValue("renderer-process-limit", "4");
        cmd->AppendSwitch("process-per-site");
        cmd->AppendSwitch("allow-file-access-from-files");
        cmd->AppendSwitch("disable-gpu");
        cmd->AppendSwitch("disable-gpu-compositing");
        cmd->AppendSwitch("disable-gpu-sandbox");
        cmd->AppendSwitch("ignore-certificate-errors");
        cmd->AppendSwitch("allow-running-insecure-content");
        cmd->AppendSwitch("disable-quic");
        cmd->AppendSwitch("no-proxy-server");
        cmd->AppendSwitch("disable-background-networking");
        cmd->AppendSwitch("disable-component-update");
    }
    IMPLEMENT_REFCOUNTING(app_config);
};

class panel_item : public CefClient,
                   public CefRenderHandler,
                   public CefLifeSpanHandler,
                   public CefLoadHandler,
                   public CefDisplayHandler,
                   public CefRequestHandler {
public:
    item_spec m_spec;
    int m_item_idx = -1;
    int m_x = 0, m_y = 0, m_w = 400, m_h = 300;
    bool m_visible = true;
    bool m_img_fetching = false;
    std::chrono::steady_clock::time_point m_last_refresh;

    SDL_Texture* m_tex = nullptr;
    int m_alloc_w = 0, m_alloc_h = 0, m_tex_w = 400, m_tex_h = 300;
    std::vector<SDL_Texture*> m_gif_frames;
    std::vector<int> m_gif_delays;
    size_t m_gif_idx = 0;
    std::chrono::steady_clock::time_point m_gif_last;

    std::mutex m_mtx;
    std::vector<uint8_t> m_buf;
    std::vector<SDL_Rect> m_dirty_rects;
    bool m_updated = false;
    bool m_full_update = false;
    bool m_retry_pending = false;
    bool m_http_fallback_tried = false;
    bool m_initial_loaded = false;
    int m_https_upgrades = 0;
    std::string m_initial_url, m_allowed_host, m_last_allowed_url, m_retry_url;
    std::chrono::steady_clock::time_point m_next_retry{};
    CefRefPtr<CefBrowser> m_browser;

    panel_item(SDL_Renderer* renderer, const item_spec& spec, int item_idx, int px, int py, int pw, int ph,
               const std::string& img_path = "", const std::string& initial_url = "")
        : m_spec(spec), m_item_idx(item_idx), m_x(px), m_y(py), m_w(pw), m_h(ph),
          m_last_refresh(std::chrono::steady_clock::now()), m_tex_w(pw), m_tex_h(ph),
          m_initial_url(initial_url), m_allowed_host(extract_url_host(initial_url)), m_last_allowed_url(initial_url)
    {
        if (m_spec.type == "image") {
            if (!img_path.empty() && !is_http_url(img_path)) {
                reload_local_image(renderer, img_path);
            }
        } else {
            m_buf.resize(static_cast<size_t>(m_w) * static_cast<size_t>(m_h) * 4, 240);
            m_tex = create_bgra_texture(renderer, m_buf.data(), m_w, m_h, true);
            m_alloc_w = m_w;
            m_alloc_h = m_h;
        }
    }

    ~panel_item() { destroy_image_textures(); }

    void destroy_image_textures() {
        if (!m_gif_frames.empty()) {
            for (SDL_Texture* t : m_gif_frames) if (t) SDL_DestroyTexture(t);
            m_gif_frames.clear(); m_gif_delays.clear(); m_gif_idx = 0; m_tex = nullptr;
        } else if (m_tex) { SDL_DestroyTexture(m_tex); m_tex = nullptr; }
    }

    bool reload_local_image(SDL_Renderer* renderer, const std::string& full_path) {
        std::ifstream in(full_path, std::ios::binary);
        if (!in.is_open()) return false;
        std::vector<unsigned char> raw((std::istreambuf_iterator<char>(in)), {});
        if (raw.empty()) return false;
        return load_image_from_memory(renderer, raw.data(), raw.size());
    }

    bool load_image_from_memory(SDL_Renderer* renderer, const unsigned char* raw, size_t len) {
        if (!renderer || !raw || len == 0) return false;
        if (len >= 6 && std::memcmp(raw, "GIF8", 4) == 0) {
            int* delays = nullptr;
            int w = 0, h = 0, frames = 0, comp = 0;
            unsigned char* data = stbi_load_gif_from_memory(raw, static_cast<int>(len), &delays, &w, &h, &frames, &comp, 4);
            if (data && frames > 0 && w > 0 && h > 0) {
                std::vector<SDL_Texture*> nf;
                std::vector<int> nd;
                size_t stride = static_cast<size_t>(w) * static_cast<size_t>(h) * 4;
                for (int f = 0; f < frames; ++f) {
                    if (SDL_Texture* t = create_gpu_safe_texture(renderer, data + f * stride, w, h)) {
                        nf.push_back(t);
                        nd.push_back((delays && delays[f] > 0) ? delays[f] : 100);
                    }
                }
                stbi_image_free(data);
                if (delays) stbi_image_free(delays);
                if (!nf.empty()) {
                    destroy_image_textures();
                    m_gif_frames = std::move(nf); m_gif_delays = std::move(nd);
                    m_gif_idx = 0; m_tex = m_gif_frames[0];
                    m_gif_last = std::chrono::steady_clock::now();
                    g_frame_dirty = true;
                    return true;
                }
            } else {
                if (data) stbi_image_free(data);
                if (delays) stbi_image_free(delays);
            }
        }
        if (SDL_Texture* t = load_image_texture_from_mem(renderer, raw, len)) {
            destroy_image_textures();
            m_tex = t;
            g_frame_dirty = true;
            return true;
        }
        return false;
    }

    bool hit(int px, int py) const {
        return m_visible && px >= m_x && px < (m_x + m_w) && py >= m_y && py < (m_y + m_h);
    }

    bool has_pending_retry() {
        std::lock_guard<std::mutex> lock(m_mtx);
        return m_retry_pending;
    }

    bool take_due_retry(std::chrono::steady_clock::time_point now, std::string& out_url) {
        std::lock_guard<std::mutex> lock(m_mtx);
        if (!m_retry_pending || m_retry_url.empty() || now < m_next_retry) return false;
        m_retry_pending = false;
        out_url = m_retry_url;
        return true;
    }

    bool update_tex(SDL_Renderer* renderer) {
        if (m_spec.type == "image") {
            if (m_gif_frames.size() > 1) {
                auto now = std::chrono::steady_clock::now();
                if (std::chrono::duration_cast<std::chrono::milliseconds>(now - m_gif_last).count() >= m_gif_delays[m_gif_idx]) {
                    m_gif_idx = (m_gif_idx + 1) % m_gif_frames.size();
                    m_tex = m_gif_frames[m_gif_idx];
                    m_gif_last = now;
                    return true;
                }
            }
            return false;
        }
        std::lock_guard<std::mutex> lock(m_mtx);
        if (!m_updated || m_buf.empty() || m_tex_w <= 0 || m_tex_h <= 0) return false;
        if (!m_tex || m_alloc_w != m_tex_w || m_alloc_h != m_tex_h) {
            if (m_tex) SDL_DestroyTexture(m_tex);
            m_tex = create_bgra_texture(renderer, nullptr, m_tex_w, m_tex_h, true);
            m_alloc_w = m_tex_w; m_alloc_h = m_tex_h;
            m_full_update = true;
        }
        if (m_tex) {
            int pitch = m_tex_w * 4;
            if (m_full_update || m_dirty_rects.empty()) {
                SDL_UpdateTexture(m_tex, nullptr, m_buf.data(), pitch);
            } else {
                for (const auto& r : m_dirty_rects) {
                    const uint8_t* ptr = m_buf.data() + (static_cast<size_t>(r.y) * m_tex_w + r.x) * 4;
                    SDL_UpdateTexture(m_tex, &r, ptr, pitch);
                }
            }
        }
        m_dirty_rects.clear();
        m_full_update = false;
        m_updated = false;
        return true;
    }

    CefRefPtr<CefRenderHandler> GetRenderHandler() override { return this; }
    CefRefPtr<CefLifeSpanHandler> GetLifeSpanHandler() override { return this; }
    CefRefPtr<CefLoadHandler> GetLoadHandler() override { return this; }
    CefRefPtr<CefDisplayHandler> GetDisplayHandler() override { return this; }
    CefRefPtr<CefRequestHandler> GetRequestHandler() override { return this; }

    bool OnBeforeBrowse(CefRefPtr<CefBrowser>, CefRefPtr<CefFrame> frame, CefRefPtr<CefRequest> request,
                        bool user_gesture, bool is_redirect) override {
        if (!frame || !frame->IsMain() || !request) return false;
        std::string url = request->GetURL().ToString();

        if (starts_with_icase(url, "https://panel-back.local")) {
            std::string back_url;
            { std::lock_guard<std::mutex> lock(m_mtx); back_url = m_last_allowed_url.empty() ? m_initial_url : m_last_allowed_url; }
            if (!back_url.empty()) frame->LoadURL(back_url);
            return true;
        }
        if (starts_with_icase(url, "data:") || starts_with_icase(url, "about:") ||
            starts_with_icase(url, "javascript:") || starts_with_icase(url, "blob:")) return false;

        bool is_external = false;
        if (m_spec.type == "file") {
            if (!starts_with_icase(url, "file://")) is_external = true;
        } else if (is_http_url(url)) {
            std::string host = extract_url_host(url);
            std::lock_guard<std::mutex> lock(m_mtx);
            if (!m_allowed_host.empty() && !host.empty() && host != m_allowed_host) {
                if (!m_initial_loaded && is_redirect && !user_gesture) {
                    m_allowed_host = host;
                    m_last_allowed_url = url;
                } else {
                    is_external = true;
                }
            }
        }

        if (is_external) {
            log_event("WARN", "Blocked external link: " + url + " (allowed: " + (m_allowed_host.empty() ? "file://" : m_allowed_host) + ")");
            std::ostringstream page;
            page << "<!DOCTYPE html><html><meta charset='utf-8'><body style='margin:0;min-height:100vh;display:flex;align-items:center;justify-content:center;background:#181c22;color:#f0f2f5;font-family:Tahoma,Arial,sans-serif;'>"
                    "<div style='max-width:640px;width:90%;background:#222832;border:1px solid #444d5c;border-radius:10px;padding:32px;text-align:center;box-shadow:0 12px 32px rgba(0,0,0,0.45);'>"
                    "<div style='font-size:42px;margin-bottom:10px;'>⛔</div>"
                    "<h2 style='margin:0 0 12px;color:#ff6b6b;font-size:26px;'>Переход заблокирован</h2>"
                    "<p style='margin:0 0 14px;font-size:17px;color:#cfd6e0;'>Переход на внешний ресурс запрещён настройками информационной панели.</p>"
                    "<p style='margin:0 0 24px;padding:10px 14px;background:#14181e;border-radius:6px;font-family:Consolas,monospace;font-size:13px;color:#93a4ba;word-break:break-all;'>"
                 << escape_html_str(url)
                 << "</p><a href='https://panel-back.local/' style='display:inline-block;padding:14px 34px;background:#2d6da3;color:#fff;text-decoration:none;border-radius:6px;font-size:20px;font-weight:bold;'>← Назад</a>"
                    "</div></body></html>";
            frame->LoadURL(make_data_html_url(page.str()));
            return true;
        }

        bool allow_http = false;
        int upgrades = 0;
        { std::lock_guard<std::mutex> lock(m_mtx); allow_http = m_http_fallback_tried; upgrades = m_https_upgrades; }
        if (!allow_http && upgrades < 5 && starts_with_icase(url, "http://")) {
            { std::lock_guard<std::mutex> lock(m_mtx); ++m_https_upgrades; }
            std::string https_url = "https://" + url.substr(7);
            log_event("INFO", std::string("HTTP->HTTPS ") + (is_redirect ? "(redirect) " : "") + url + " -> " + https_url);
            frame->LoadURL(https_url);
            return true;
        }
        return false;
    }

    void OnFullscreenModeChange(CefRefPtr<CefBrowser> b, bool) override {
        if (b) { b->GetHost()->WasResized(); b->GetHost()->Invalidate(PET_VIEW); }
    }

    bool OnBeforePopup(CefRefPtr<CefBrowser> browser, CefRefPtr<CefFrame>,
#if CEF_VERSION_MAJOR >= 131
                       int,
#endif
                       const CefString& target_url, const CefString&, CefLifeSpanHandler::WindowOpenDisposition,
                       bool, const CefPopupFeatures&, CefWindowInfo&, CefRefPtr<CefClient>&, CefBrowserSettings&,
                       CefRefPtr<CefDictionaryValue>&, bool*) override {
        if (browser && browser->GetMainFrame() && !target_url.empty()) browser->GetMainFrame()->LoadURL(target_url);
        return true;
    }

    void OnAfterCreated(CefRefPtr<CefBrowser> b) override {
        m_browser = b;
        b->GetHost()->WasResized();
        b->GetHost()->Invalidate(PET_VIEW);
    }

    void OnLoadEnd(CefRefPtr<CefBrowser> b, CefRefPtr<CefFrame> frame, int) override {
        if (frame && frame->IsMain()) {
            std::string cur = frame->GetURL().ToString();
            if (!starts_with_icase(cur, "data:") && !starts_with_icase(cur, "about:")) {
                std::lock_guard<std::mutex> lock(m_mtx);
                m_retry_pending = false; m_https_upgrades = 0;
                m_initial_loaded = true; m_last_allowed_url = cur;
                m_last_refresh = std::chrono::steady_clock::now();
            }
            b->GetHost()->WasResized();
            b->GetHost()->Invalidate(PET_VIEW);
        }
    }

    void OnLoadError(CefRefPtr<CefBrowser>, CefRefPtr<CefFrame> frame, ErrorCode errorCode,
                     const CefString& errorText, const CefString& failedUrl) override {
        if (errorCode == ERR_ABORTED || !frame || !frame->IsMain()) return;
        std::string url = failedUrl.ToString();
        if (starts_with_icase(url, "data:")) return;
        int ec = static_cast<int>(errorCode);
        if (starts_with_icase(url, "https://") && starts_with_icase(trim_str(m_spec.target), "http://") &&
            !m_http_fallback_tried && (ec == -107 || ec == -113 || ec == -100 || ec == -324)) {
            m_http_fallback_tried = true;
            std::string fb = "http://" + url.substr(8);
            log_event("WARN", "HTTPS->HTTP fallback URL=" + fb);
            frame->LoadURL(fb);
            return;
        }
        std::string err = errorText.ToString();
        {
            std::lock_guard<std::mutex> lock(m_mtx);
            m_retry_url = url; m_retry_pending = true;
            m_next_retry = std::chrono::steady_clock::now() + std::chrono::seconds(30);
            m_last_refresh = std::chrono::steady_clock::now();
        }
        log_event("ERROR", "CEF LoadError [" + std::to_string(ec) + " " + err + "] URL=" + url + " (retry in 30s)");
        std::ostringstream page;
        page << "<!DOCTYPE html><html><meta charset='utf-8'><body style='background:#1e2228;color:#f0f0f0;font-family:Tahoma,sans-serif;padding:32px;font-size:20px;line-height:1.5;'>"
                "<h2 style='color:#ff6b6b;margin-top:0;'>Ошибка загрузки страницы</h2>"
                "<p><b>Код:</b> " << escape_html_str(err) << " (" << ec << ")</p>"
                "<p style='word-break:break-all;'><b>URL:</b> " << escape_html_str(url) << "</p>"
                "<p style='color:#9aa6b8;'>Повторная попытка через 30 сек…</p></body></html>";
        frame->LoadURL(make_data_html_url(page.str()));
    }

    bool OnConsoleMessage(CefRefPtr<CefBrowser>, cef_log_severity_t level, const CefString& message,
                          const CefString& source, int line) override {
        if (level >= LOGSEVERITY_ERROR)
            log_event("ERROR", "CEF JS: " + message.ToString() + " (" + source.ToString() + ":" + std::to_string(line) + ")");
        return false;
    }

    void OnBeforeClose(CefRefPtr<CefBrowser>) override { m_browser = nullptr; }

    void GetViewRect(CefRefPtr<CefBrowser>, CefRect& rect) override {
        std::lock_guard<std::mutex> lock(m_mtx);
        rect.Set(0, 0, m_w, m_h);
    }

    void OnPaint(CefRefPtr<CefBrowser>, PaintElementType type, const RectList& rects,
                 const void* buffer, int pw, int ph) override {
        if (type != PET_VIEW || !buffer || pw <= 0 || ph <= 0) return;
        std::lock_guard<std::mutex> lock(m_mtx);
        size_t need = static_cast<size_t>(pw) * static_cast<size_t>(ph) * 4;
        bool resized = (m_tex_w != pw || m_tex_h != ph || m_buf.size() != need);
        if (resized || m_full_update || rects.empty() || m_dirty_rects.size() + rects.size() > 16) {
            m_tex_w = pw; m_tex_h = ph;
            m_buf.resize(need);
            std::memcpy(m_buf.data(), buffer, need);
            m_dirty_rects.clear();
            m_full_update = true;
        } else {
            const uint8_t* src = static_cast<const uint8_t*>(buffer);
            for (const auto& rc : rects) {
                int rx = std::clamp(rc.x, 0, pw), ry = std::clamp(rc.y, 0, ph);
                int rw = std::clamp(rc.width, 0, pw - rx), rh = std::clamp(rc.height, 0, ph - ry);
                if (rw <= 0 || rh <= 0) continue;
                for (int y = ry; y < ry + rh; ++y) {
                    size_t off = (static_cast<size_t>(y) * pw + rx) * 4;
                    std::memcpy(m_buf.data() + off, src + off, static_cast<size_t>(rw) * 4);
                }
                m_dirty_rects.push_back(SDL_Rect{rx, ry, rw, rh});
            }
        }
        m_updated = true;
        g_frame_dirty = true;
    }

    IMPLEMENT_REFCOUNTING(panel_item);
};

#ifdef _WIN32
static BOOL WINAPI win_ctrl_handler(DWORD type) {
    if (type == CTRL_C_EVENT || type == CTRL_CLOSE_EVENT || type == CTRL_BREAK_EVENT) {
        g_quit_requested = true;
        return TRUE;
    }
    return FALSE;
}
#endif

int main(int argc, char* argv[]) {
#ifdef _WIN32
    CefMainArgs main_args(GetModuleHandle(nullptr));
#else
    CefMainArgs main_args(argc, argv);
#endif

    CefRefPtr<app_config> app(new app_config());
    int code = CefExecuteProcess(main_args, app, nullptr);
    if (code >= 0) return code;

    std::string base_dir = get_exe_dir();
    g_base_dir = base_dir;

#ifdef _WIN32
    HANDLE single_inst = CreateMutexA(nullptr, TRUE, "Local\\MinimalCefWorkspace_SingleInstance");
    if (single_inst && GetLastError() == ERROR_ALREADY_EXISTS) {
        log_event("WARN", "Second instance launch blocked (already running)");
        CloseHandle(single_inst);
        return 0;
    }
#endif

    log_event("INFO", std::string("=== START MinimalCefWorkspace v") + APP_VERSION + " in " + base_dir + " ===");

    CefSettings settings;
    settings.windowless_rendering_enabled = true;
    settings.no_sandbox = true;
    settings.log_severity = LOGSEVERITY_WARNING;
    CefString(&settings.log_file).FromString(base_dir + "cef.log");

    if (!CefInitialize(main_args, settings, app, nullptr)) {
        log_event("ERROR", "FATAL: CefInitialize() failed");
#ifdef _WIN32
        if (single_inst) CloseHandle(single_inst);
#endif
        return -1;
    }

#ifdef _WIN32
    SetConsoleCtrlHandler(win_ctrl_handler, TRUE);
#endif

    if (SDL_Init(SDL_INIT_VIDEO) != 0) {
        log_event("ERROR", std::string("SDL_Init failed: ") + SDL_GetError());
    }

    {
        std::ofstream df(base_dir + "demo_local.html");
        df << "<!DOCTYPE html><html><body style='background:#f5f5f5;color:#222;font-family:sans-serif;padding:20px;'>"
              "<h3>Локальный файл (demo_local.html)</h3><p>Управляется через Web-панель.</p></body></html>";
    }

    {
        std::lock_guard<std::mutex> lock(state_mtx);
        global_cfg = load_config(base_dir);
        sweep_expired_locked(base_dir);
        reload_requested = false;
        prune_expired_requested = false;
    }

    int port = global_cfg.port;
    bool force_sw = global_cfg.software_render;

    SDL_DisplayMode dm{};
    int init_w = 1280, init_h = 720;
    if (SDL_GetDesktopDisplayMode(0, &dm) == 0 && dm.w > 0 && dm.h > 0) { init_w = dm.w; init_h = dm.h; }

    SDL_Window* window = SDL_CreateWindow(
        "Workspace", SDL_WINDOWPOS_UNDEFINED, SDL_WINDOWPOS_UNDEFINED, init_w, init_h,
        SDL_WINDOW_SHOWN | SDL_WINDOW_FULLSCREEN_DESKTOP | SDL_WINDOW_BORDERLESS | SDL_WINDOW_ALLOW_HIGHDPI);

    SDL_SetHint(SDL_HINT_RENDER_SCALE_QUALITY, "1");
    SDL_Renderer* renderer = nullptr;
    if (!force_sw) {
        renderer = SDL_CreateRenderer(window, -1, SDL_RENDERER_ACCELERATED | SDL_RENDERER_PRESENTVSYNC);
        if (!renderer) renderer = SDL_CreateRenderer(window, -1, SDL_RENDERER_ACCELERATED);
    }
    if (!renderer) renderer = SDL_CreateRenderer(window, -1, SDL_RENDERER_SOFTWARE);

    bool has_vsync = false;
    if (renderer) {
        SDL_RendererInfo rinfo{};
        if (SDL_GetRendererInfo(renderer, &rinfo) == 0) {
            has_vsync = (rinfo.flags & SDL_RENDERER_PRESENTVSYNC) != 0;
            log_event("INFO", std::string("SDL Renderer: ") + (rinfo.name ? rinfo.name : "unknown") +
                      " (max tex " + std::to_string(rinfo.max_texture_width) + "x" +
                      std::to_string(rinfo.max_texture_height) + ", vsync=" + (has_vsync ? "1" : "0") + ")");
        }
    } else {
        log_event("ERROR", std::string("FATAL: SDL_CreateRenderer failed: ") + SDL_GetError());
    }

    int draw_w = init_w, draw_h = init_h;
    if (!renderer || SDL_GetRendererOutputSize(renderer, &draw_w, &draw_h) != 0 || draw_w <= 0 || draw_h <= 0)
        SDL_GetWindowSize(window, &draw_w, &draw_h);
    log_event("INFO", "Drawable size: " + std::to_string(draw_w) + "x" + std::to_string(draw_h));

    {
        std::lock_guard<std::mutex> lock(state_mtx);
        g_screen_w = std::max(640, draw_w);
        g_screen_h = std::max(480, draw_h);
        if (global_cfg.auto_size) { global_cfg.width = g_screen_w; global_cfg.height = g_screen_h; }
    }

    SDL_Texture* bg_tex = nullptr;
    std::vector<CefRefPtr<panel_item>> panels;
    struct pending_browser { CefRefPtr<panel_item> item; std::string url; uint64_t gen; };
    std::deque<pending_browser> pending_browsers;
    auto next_browser_spawn = std::chrono::steady_clock::now();

    bool delayed_updater_pending = false;
    std::string delayed_staged_path;
    auto delayed_updater_at = std::chrono::steady_clock::now();

    auto schedule_updater_exit = [&](const std::string& staged_path) {
        delayed_updater_pending = true;
        delayed_staged_path = staged_path;
        delayed_updater_at = std::chrono::steady_clock::now() + std::chrono::milliseconds(600);
    };

    auto start_update_check = [&](const std::string& raw_url) {
        std::string url = trim_str(raw_url);
        if (url.empty()) {
            std::lock_guard<std::mutex> lock(state_mtx);
            g_upd.state = "error";
            g_upd.message = "Не указан URL обновлений";
            return;
        }
        if (!is_http_url(url)) url = "https://" + url;
        log_event("INFO", "Checking updates at: " + url);
        start_url_fetch(url, true, false,
            [url](bool ok, int st, int ec, std::vector<unsigned char>&& data) {
                std::lock_guard<std::mutex> lock(state_mtx);
                if (!ok || st < 200 || st >= 300 || data.empty()) {
                    g_upd.state = "error";
                    g_upd.message = "Ошибка проверки (HTTP " + std::to_string(st) + ", err=" + std::to_string(ec) + ")";
                    log_event("ERROR", "Update check failed: " + url + " -> " + g_upd.message);
                    return;
                }
                std::string json(reinterpret_cast<const char*>(data.data()), data.size());
                std::string ver, dl_url, notes;
                if (!parse_update_manifest(json, ver, dl_url, notes)) {
                    g_upd.state = "error";
                    g_upd.message = "Не удалось распознать manifest (нет version/url или релиз без .exe)";
                    log_event("ERROR", "Update manifest parse failed from: " + url);
                    return;
                }
                g_upd.latest_version = ver;
                g_upd.download_url = dl_url;
                g_upd.notes = notes;
                if (is_newer_version(APP_VERSION, ver)) {
                    g_upd.state = "available";
                    g_upd.message = "Доступно обновление: " + ver;
                    log_event("INFO", "Update available: " + ver + " (" + dl_url + ")");
                } else {
                    g_upd.state = "up_to_date";
                    g_upd.message = "Установлена актуальная версия (" + std::string(APP_VERSION) + ")";
                    log_event("INFO", "Already up to date (local=" + std::string(APP_VERSION) + ", remote=" + ver + ")");
                }
            }, 2u * 1024u * 1024u, true);
    };

    auto start_update_download = [&](const std::string& dl_url) {
        log_event("INFO", "Downloading update binary: " + dl_url);
        start_url_fetch(dl_url, true, false,
            [base_dir, dl_url, &schedule_updater_exit](bool ok, int st, int ec, std::vector<unsigned char>&& data) {
                if (!ok || st < 200 || st >= 300 || !is_valid_binary_payload(data.data(), data.size())) {
                    std::lock_guard<std::mutex> lock(state_mtx);
                    g_upd.state = "error";
                    g_upd.message = "Ошибка загрузки файла (HTTP " + std::to_string(st) +
                                    ", err=" + std::to_string(ec) + ", " + std::to_string(data.size()) + " Б)";
                    log_event("ERROR", "Update binary download invalid: " + dl_url + " -> " + g_upd.message);
                    return;
                }
#ifdef _WIN32
                std::string staged = base_dir + "MinimalCefWorkspace.new.exe";
#else
                std::string staged = base_dir + "MinimalCefWorkspace.new";
#endif
                std::ofstream out(staged, std::ios::binary | std::ios::trunc);
                out.write(reinterpret_cast<const char*>(data.data()), static_cast<std::streamsize>(data.size()));
                out.close();
                if (!out) {
                    std::lock_guard<std::mutex> lock(state_mtx);
                    g_upd.state = "error";
                    g_upd.message = "Не удалось сохранить скачанный файл на диск";
                    log_event("ERROR", "Failed to write staged update: " + staged);
                    return;
                }
                {
                    std::lock_guard<std::mutex> lock(state_mtx);
                    g_upd.state = "applying";
                    g_upd.message = "Установка обновления и перезапуск...";
                }
                log_event("INFO", "Update downloaded (" + std::to_string(data.size()) + " bytes), scheduling restart");
                schedule_updater_exit(staged);
            }, 64u * 1024u * 1024u, true);
    };

    auto fetch_remote_panel_image = [&](CefRefPtr<panel_item> item, uint64_t gen) {
        std::string url = trim_str(item->m_spec.target);
        if (!is_http_url(url) || item->m_img_fetching) return;
        item->m_img_fetching = true;
        start_url_fetch(url, true, true,
            [renderer, item, gen, url](bool ok, int st, int ec, std::vector<unsigned char>&& data) {
                item->m_img_fetching = false;
                item->m_last_refresh = std::chrono::steady_clock::now();
                if (gen != g_panel_gen) return;
                if (ok && !data.empty() && item->load_image_from_memory(renderer, data.data(), data.size()))
                    log_event("INFO", "Remote image loaded: " + url + " (" + std::to_string(data.size()) + " bytes)");
                else
                    log_event("ERROR", "Remote image failed: " + url + " (http=" + std::to_string(st) + ", err=" + std::to_string(ec) + ")");
            });
    };

    auto rebuild_panels = [&](const app_settings& cfg) {
        ++g_panel_gen;
        uint64_t cur_gen = g_panel_gen;
        pending_browsers.clear();

        for (auto& p : panels) if (p->m_browser) p->m_browser->GetHost()->CloseBrowser(true);
        panels.clear();

        if (renderer) SDL_GetRendererOutputSize(renderer, &draw_w, &draw_h);
        if (bg_tex) { SDL_DestroyTexture(bg_tex); bg_tex = nullptr; }

        if (is_http_url(cfg.background)) {
            bg_tex = create_fallback_bg(renderer);
            std::string bg_url = trim_str(cfg.background);
            log_event("INFO", "Background fetching from URL: " + bg_url);
            start_url_fetch(bg_url, true, true,
                [renderer, &bg_tex, cur_gen, bg_url](bool ok, int st, int ec, std::vector<unsigned char>&& data) {
                    if (cur_gen != g_panel_gen) return;
                    if (ok && !data.empty()) {
                        if (SDL_Texture* t = load_image_texture_from_mem(renderer, data.data(), data.size())) {
                            if (bg_tex) SDL_DestroyTexture(bg_tex);
                            bg_tex = t;
                            g_frame_dirty = true;
                            log_event("INFO", "Remote background loaded: " + bg_url);
                            return;
                        }
                    }
                    log_event("ERROR", "Remote background failed: " + bg_url + " (http=" + std::to_string(st) + ", err=" + std::to_string(ec) + ")");
                });
        } else {
            std::string loaded_bg;
            bg_tex = load_background_local(renderer, base_dir, cfg.background, loaded_bg);
            log_event("INFO", "Background loaded: " + loaded_bg + (bg_tex ? " [OK]" : " [NULL]"));
        }

        std::string now_iso = current_local_iso_minute();
        for (size_t idx = 0; idx < cfg.items.size(); ++idx) {
            const auto& it = cfg.items[idx];
            if (it.hidden) continue;
            int px = static_cast<int>(std::lround(static_cast<double>(it.x) * draw_w / cfg.width));
            int py = static_cast<int>(std::lround(static_cast<double>(it.y) * draw_h / cfg.height));
            int pw = std::max(16, static_cast<int>(std::lround(static_cast<double>(it.w) * draw_w / cfg.width)));
            int ph = std::max(16, static_cast<int>(std::lround(static_cast<double>(it.h) * draw_h / cfg.height)));

            if (it.type == "image") {
                bool remote = is_http_url(it.target);
                std::string src = remote ? trim_str(it.target) : resolve_path(base_dir, it.target);
                CefRefPtr<panel_item> item = new panel_item(renderer, it, static_cast<int>(idx), px, py, pw, ph, src);
                item->m_visible = is_item_active(it, now_iso);
                panels.push_back(item);
                if (remote) fetch_remote_panel_image(item, cur_gen);
            } else {
                std::string url = format_cef_url(base_dir, it.type, it.target);
                CefRefPtr<panel_item> item = new panel_item(renderer, it, static_cast<int>(idx), px, py, pw, ph, "", url);
                item->m_visible = is_item_active(it, now_iso);
                panels.push_back(item);
                pending_browsers.push_back({item, url, cur_gen});
            }
        }

        std::stable_sort(panels.begin(), panels.end(),
            [](const CefRefPtr<panel_item>& a, const CefRefPtr<panel_item>& b) { return a->m_spec.z < b->m_spec.z; });
        next_browser_spawn = std::chrono::steady_clock::now();
        g_frame_dirty = true;
        log_event("INFO", "Panels rebuilt: active=" + std::to_string(panels.size()));
    };

    auto reload_panel_browser = [&](CefRefPtr<panel_item>& p, bool ignore_cache) {
        if (!p->m_browser) return;
        CefRefPtr<CefFrame> mf = p->m_browser->GetMainFrame();
        if (mf && starts_with_icase(mf->GetURL().ToString(), "data:"))
            mf->LoadURL(format_cef_url(base_dir, p->m_spec.type, p->m_spec.target));
        else if (ignore_cache) p->m_browser->ReloadIgnoreCache();
        else p->m_browser->Reload();
    };

    bool hb_first_logged = false, hb_last_ok = true;
    auto last_hb_tp = std::chrono::steady_clock::now() - std::chrono::hours(1);
    auto send_heartbeat = [&](const std::string& hb_url) {
        if (hb_url.empty()) return;
        std::string url = is_http_url(hb_url) ? hb_url : ("https://" + hb_url);
        start_url_fetch(url, true, false,
            [url, &hb_first_logged, &hb_last_ok](bool ok, int st, int ec, std::vector<unsigned char>&&) {
                bool good = ok && (st >= 200 && st < 400);
                std::string msg = good ? ("HTTP " + std::to_string(st) + " (OK)")
                                       : (ok ? ("HTTP " + std::to_string(st)) : ("Ошибка сети (" + std::to_string(ec) + ")"));
                { std::lock_guard<std::mutex> lock(state_mtx); g_hb_last_time = current_local_hms(); g_hb_last_status = msg; }
                if (!hb_first_logged || good != hb_last_ok) {
                    hb_first_logged = true; hb_last_ok = good;
                    log_event(good ? "INFO" : "WARN", "Heartbeat -> " + url + " : " + msg);
                }
            });
    };

    { std::lock_guard<std::mutex> lock(state_mtx); rebuild_panels(global_cfg); }
    std::thread(http_server_loop, port, base_dir).detach();

    auto map_mouse = [&](int raw_x, int raw_y, int& out_x, int& out_y) {
        int win_w = 1, win_h = 1;
        SDL_GetWindowSize(window, &win_w, &win_h);
        if (renderer) SDL_GetRendererOutputSize(renderer, &draw_w, &draw_h);
        out_x = (win_w > 0) ? (raw_x * draw_w / win_w) : raw_x;
        out_y = (win_h > 0) ? (raw_y * draw_h / win_h) : raw_y;
    };

    auto find_target_panel = [&](int mx, int my) -> CefRefPtr<panel_item> {
        for (int i = static_cast<int>(panels.size()) - 1; i >= 0; --i)
            if (panels[i]->hit(mx, my)) return panels[i];
        return nullptr;
    };

    auto last_periodic = std::chrono::steady_clock::now();
    bool running = true;

    while (running && !g_quit_requested) {
        auto now_tp = std::chrono::steady_clock::now();

        if (delayed_updater_pending && now_tp >= delayed_updater_at) {
            delayed_updater_pending = false;
            if (launch_self_updater(base_dir, delayed_staged_path)) {
                log_event("INFO", "Updater helper started, exiting for binary swap...");
                running = false;
                break;
            } else {
                std::lock_guard<std::mutex> lock(state_mtx);
                g_upd.state = "error";
                g_upd.message = "Не удалось запустить скрипт обновления";
                log_event("ERROR", "Failed to launch self-updater helper");
            }
        }

        {
            bool do_chk = false, do_inst = false, do_apply_staged = false;
            std::string chk_url, inst_url, staged_p;
            {
                std::lock_guard<std::mutex> lock(state_mtx);
                if (update_check_requested) { update_check_requested = false; do_chk = true; chk_url = global_cfg.update_url; }
                if (update_install_requested) { update_install_requested = false; do_inst = true; inst_url = g_upd.download_url; }
                if (update_apply_staged_requested) { update_apply_staged_requested = false; do_apply_staged = true; staged_p = g_staged_update_path; }
            }
            if (do_chk) start_update_check(chk_url);
            if (do_inst && !inst_url.empty()) start_update_download(inst_url);
            if (do_apply_staged && !staged_p.empty()) schedule_updater_exit(staged_p);
        }

        if (!pending_browsers.empty() && now_tp >= next_browser_spawn) {
            auto pb = pending_browsers.front();
            pending_browsers.pop_front();
            if (pb.gen == g_panel_gen && std::find(panels.begin(), panels.end(), pb.item) != panels.end()) {
                pb.item->m_last_refresh = now_tp;
                CefWindowInfo info;
                info.SetAsWindowless(0);
                CefBrowserSettings bset;
                bset.windowless_frame_rate = 30;
                bset.background_color = CefColorSetARGB(255, 255, 255, 255);
                CefBrowserHost::CreateBrowser(info, pb.item, pb.url, bset, nullptr, nullptr);
                log_event("INFO", "Browser spawned: " + pb.url);
                next_browser_spawn = now_tp + std::chrono::milliseconds(350);
            }
        }

        if (std::chrono::duration_cast<std::chrono::seconds>(now_tp - last_periodic).count() >= 1) {
            last_periodic = now_tp;
            std::string hb_url; int hb_sec = 0; bool hb_force = false;
            {
                std::lock_guard<std::mutex> lock(state_mtx);
                sweep_expired_locked(base_dir);
                hb_url = global_cfg.heartbeat_url; hb_sec = global_cfg.heartbeat_sec;
                if (heartbeat_now_requested) { heartbeat_now_requested = false; hb_force = true; }
            }
            if (!hb_url.empty() && hb_sec > 0 &&
                (hb_force || std::chrono::duration_cast<std::chrono::seconds>(now_tp - last_hb_tp).count() >= hb_sec)) {
                last_hb_tp = now_tp;
                send_heartbeat(hb_url);
            }

            std::string now_iso = current_local_iso_minute();
            for (auto& p : panels) {
                bool vis = is_item_active(p->m_spec, now_iso);
                if (vis != p->m_visible) { p->m_visible = vis; g_frame_dirty = true; }
                std::string retry_url;
                if (p->m_browser && p->take_due_retry(now_tp, retry_url)) {
                    log_event("INFO", "Auto-retry URL=" + retry_url);
                    p->m_browser->GetMainFrame()->LoadURL(retry_url);
                }
                if (p->m_visible && p->m_spec.refresh_sec > 0) {
                    auto elapsed = std::chrono::duration_cast<std::chrono::seconds>(now_tp - p->m_last_refresh).count();
                    if (elapsed >= p->m_spec.refresh_sec) {
                        if (p->m_spec.type == "image") {
                            if (is_http_url(p->m_spec.target)) {
                                if (!p->m_img_fetching) {
                                    p->m_last_refresh = now_tp;
                                    log_event("INFO", "Timer refresh remote image: " + p->m_spec.target);
                                    fetch_remote_panel_image(p, g_panel_gen);
                                }
                            } else {
                                p->m_last_refresh = now_tp;
                                if (p->reload_local_image(renderer, resolve_path(base_dir, p->m_spec.target))) {
                                    log_event("INFO", "Timer refresh local image: " + p->m_spec.target);
                                }
                            }
                        } else if (p->m_browser && !p->m_browser->IsLoading() && !p->has_pending_retry()) {
                            p->m_last_refresh = now_tp;
                            log_event("INFO", "Timer refresh page: " + p->m_spec.target);
                            reload_panel_browser(p, true);
                        }
                    }
                }
            }
        }

        {
            bool need_reload = false, need_prune = false;
            app_settings cfg_copy;
            {
                std::lock_guard<std::mutex> lock(state_mtx);
                if (reload_requested) { reload_requested = prune_expired_requested = false; need_reload = true; cfg_copy = global_cfg; }
                else if (prune_expired_requested) { prune_expired_requested = false; need_prune = true; }
            }
            if (need_reload) {
                rebuild_panels(cfg_copy);
            } else if (need_prune) {
                std::string now_iso = current_local_iso_minute();
                for (auto it = panels.begin(); it != panels.end(); ) {
                    if (is_item_expired((*it)->m_spec, now_iso)) {
                        log_event("INFO", "Item expired and hidden: " + (*it)->m_spec.target);
                        if ((*it)->m_browser) (*it)->m_browser->GetHost()->CloseBrowser(true);
                        it = panels.erase(it);
                        g_frame_dirty = true;
                    } else ++it;
                }
            }
        }

        SDL_Event ev;
        while (SDL_PollEvent(&ev)) {
            if (ev.type == SDL_QUIT) running = false;
            else if (ev.type == SDL_WINDOWEVENT) g_frame_dirty = true;
            else if (ev.type == SDL_KEYDOWN) {
                SDL_Keycode sym = ev.key.keysym.sym;
                SDL_Keymod mod = SDL_GetModState();
                if ((mod & KMOD_CTRL) && (mod & KMOD_SHIFT) && sym == SDLK_q) {
                    log_event("INFO", "Exit requested via Ctrl+Shift+Q");
                    running = false;
                } else if (sym == SDLK_F5) {
                    log_event("INFO", "Manual refresh triggered via F5");
                    for (auto& p : panels) {
                        if (p->m_spec.type == "image") {
                            if (is_http_url(p->m_spec.target)) fetch_remote_panel_image(p, g_panel_gen);
                            else p->reload_local_image(renderer, resolve_path(base_dir, p->m_spec.target));
                        } else {
                            reload_panel_browser(p, true);
                        }
                    }
                }
            } else if ((ev.type == SDL_MOUSEBUTTONDOWN || ev.type == SDL_MOUSEBUTTONUP) && ev.button.button == SDL_BUTTON_LEFT) {
                int mx = 0, my = 0;
                map_mouse(ev.button.x, ev.button.y, mx, my);
                if (auto p = find_target_panel(mx, my); p && p->m_browser) {
                    CefMouseEvent cev; cev.x = mx - p->m_x; cev.y = my - p->m_y;
                    if (ev.type == SDL_MOUSEBUTTONDOWN) p->m_browser->GetHost()->SetFocus(true);
                    p->m_browser->GetHost()->SendMouseClickEvent(cev, MBT_LEFT, ev.type == SDL_MOUSEBUTTONUP, 1);
                }
            } else if (ev.type == SDL_MOUSEMOTION) {
                int mx = 0, my = 0;
                map_mouse(ev.motion.x, ev.motion.y, mx, my);
                if (auto p = find_target_panel(mx, my); p && p->m_browser) {
                    CefMouseEvent cev; cev.x = mx - p->m_x; cev.y = my - p->m_y;
                    p->m_browser->GetHost()->SendMouseMoveEvent(cev, false);
                }
            } else if (ev.type == SDL_MOUSEWHEEL) {
                int rx = 0, ry = 0, mx = 0, my = 0;
                SDL_GetMouseState(&rx, &ry);
                map_mouse(rx, ry, mx, my);
                if (auto p = find_target_panel(mx, my); p && p->m_browser) {
                    CefMouseEvent cev; cev.x = mx - p->m_x; cev.y = my - p->m_y;
                    p->m_browser->GetHost()->SendMouseWheelEvent(cev, ev.wheel.x * 120, ev.wheel.y * 120);
                }
            }
        }

        CefDoMessageLoopWork();

        bool drew = false;
        if (renderer) {
            bool dirty = g_frame_dirty.exchange(false);
            for (auto& p : panels) {
                if (p->m_visible && p->update_tex(renderer)) dirty = true;
            }
            if (dirty) {
                SDL_GetRendererOutputSize(renderer, &draw_w, &draw_h);
                SDL_SetRenderDrawColor(renderer, 36, 40, 48, 255);
                SDL_RenderClear(renderer);
                if (bg_tex) { SDL_Rect dst{0, 0, draw_w, draw_h}; SDL_RenderCopy(renderer, bg_tex, nullptr, &dst); }
                for (auto& p : panels) {
                    if (!p->m_visible || !p->m_tex) continue;
                    SDL_Rect dst{p->m_x, p->m_y, p->m_w, p->m_h};
                    SDL_RenderCopy(renderer, p->m_tex, nullptr, &dst);
                }
                SDL_RenderPresent(renderer);
                drew = true;
            }
        }

        if (!drew || !has_vsync) SDL_Delay(16);
    }

    log_event("INFO", "Shutting down MinimalCefWorkspace...");
    g_shutting_down = true;
    server_running = false;
    pending_browsers.clear();
    sock_t srv_to_close = g_srv_sock.exchange(INVALID_SOCK);
    if (srv_to_close != INVALID_SOCK) CLOSE_SOCK(srv_to_close);

    {
        auto fetches = std::move(g_active_fetches);
        g_active_fetches.clear();
        for (auto& f : fetches) if (f) f->Cancel();
    }
    for (auto& p : panels) if (p->m_browser) p->m_browser->GetHost()->CloseBrowser(true);

    auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while (std::chrono::steady_clock::now() < deadline) {
        bool any_open = false;
        for (auto& p : panels) if (p->m_browser) { any_open = true; break; }
        if (!any_open) break;
        CefDoMessageLoopWork();
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }

    if (bg_tex) SDL_DestroyTexture(bg_tex);
    panels.clear();
    if (renderer) SDL_DestroyRenderer(renderer);
    if (window) SDL_DestroyWindow(window);
    SDL_Quit();
    CefShutdown();
    log_event("INFO", "=== EXIT clean ===");
#ifdef _WIN32
    if (single_inst) CloseHandle(single_inst);
#endif
    return 0;
}
