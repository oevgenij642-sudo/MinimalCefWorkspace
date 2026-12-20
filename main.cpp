#include <iostream>
#include <vector>
#include <string>
#include <sstream>
#include <fstream>
#include <filesystem>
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
#include "include/wrapper/cef_helpers.h"

namespace fs = std::filesystem;

struct item_spec {
    std::string type;
    int x = 0;
    int y = 0;
    int w = 400;
    int h = 300;
    std::string target;
    std::string schedule_mode = "always";
    std::string start_dt;
    std::string end_dt;
    int refresh_min = 0;
    int z = 0;
    bool hidden = false;
};

struct app_settings {
    int port = 8080;
    int width = 1360;
    int height = 840;
    std::string background = "background.png";
    std::string auth_user = "admin";
    std::string auth_pass = "admin123";
    bool software_render = false;
    std::vector<item_spec> items;
};

std::mutex state_mtx;
app_settings global_cfg;
bool reload_requested = false;
bool prune_expired_requested = false;
std::atomic<bool> server_running{true};
std::atomic<bool> g_quit_requested{false};
std::atomic<sock_t> g_srv_sock{INVALID_SOCK};

std::mutex auth_mtx;
std::set<std::string> active_sessions;
std::string g_base_dir;

struct preview_frame {
    int w = 0;
    int h = 0;
    std::vector<uint8_t> bgra;
};
std::mutex preview_mtx;
std::vector<preview_frame> g_previews;

std::string
encode_bgra_to_bmp(const preview_frame& pf)
{
    if (pf.w <= 0 || pf.h <= 0 || pf.bgra.size() < static_cast<size_t>(pf.w) * pf.h * 4) return "";
    int w = pf.w, h = pf.h;
    int row_stride = (w * 3 + 3) & ~3;
    uint32_t img_size = static_cast<uint32_t>(row_stride) * static_cast<uint32_t>(h);
    uint32_t file_size = 54u + img_size;
    std::string out(file_size, '\0');
    auto put32 = [&](size_t off, uint32_t v) {
        out[off + 0] = static_cast<char>(v & 0xFF);
        out[off + 1] = static_cast<char>((v >> 8) & 0xFF);
        out[off + 2] = static_cast<char>((v >> 16) & 0xFF);
        out[off + 3] = static_cast<char>((v >> 24) & 0xFF);
    };
    out[0] = 'B'; out[1] = 'M';
    put32(2, file_size);
    put32(10, 54);
    put32(14, 40);
    put32(18, static_cast<uint32_t>(w));
    put32(22, static_cast<uint32_t>(-h));
    out[26] = 1; out[28] = 24;
    put32(34, img_size);
    for (int y = 0; y < h; ++y) {
        const uint8_t* srow = pf.bgra.data() + static_cast<size_t>(y) * w * 4;
        char* drow = &out[54 + static_cast<size_t>(y) * row_stride];
        for (int x = 0; x < w; ++x) {
            drow[x * 3 + 0] = static_cast<char>(srow[x * 4 + 0]);
            drow[x * 3 + 1] = static_cast<char>(srow[x * 4 + 1]);
            drow[x * 3 + 2] = static_cast<char>(srow[x * 4 + 2]);
        }
    }
    return out;
}

std::string
current_local_iso_minute()
{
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
    return std::string(buf);
}

void
append_log(const std::string& base_dir, const std::string& msg)
{
    std::ofstream out(base_dir + "startup.log", std::ios::app);
    if (out.is_open()) {
        out << "[" << current_local_iso_minute() << "] " << msg << "\n";
        out.flush();
    }
}

bool
starts_with_icase(const std::string& str, const std::string& pref)
{
    if (str.size() < pref.size()) return false;
    for (size_t i = 0; i < pref.size(); ++i) {
        if (std::tolower(static_cast<unsigned char>(str[i])) !=
            std::tolower(static_cast<unsigned char>(pref[i]))) {
            return false;
        }
    }
    return true;
}

std::string
trim_str(const std::string& s)
{
    size_t a = 0;
    while (a < s.size() && std::isspace(static_cast<unsigned char>(s[a]))) ++a;
    size_t b = s.size();
    while (b > a && std::isspace(static_cast<unsigned char>(s[b - 1]))) --b;
    return s.substr(a, b - a);
}

bool
ends_with_icase(const std::string& str, const std::string& suf)
{
    if (str.size() < suf.size()) return false;
    size_t off = str.size() - suf.size();
    for (size_t i = 0; i < suf.size(); ++i) {
        if (std::tolower(static_cast<unsigned char>(str[off + i])) !=
            std::tolower(static_cast<unsigned char>(suf[i]))) {
            return false;
        }
    }
    return true;
}

std::string
generate_session_token()
{
    static const char* hex = "0123456789abcdef";
    std::random_device rd;
    std::mt19937_64 gen(rd());
    std::uniform_int_distribution<uint64_t> dis;
    std::string tok;
    tok.reserve(32);
    for (int k = 0; k < 2; ++k) {
        uint64_t v = dis(gen);
        for (int i = 0; i < 16; ++i) {
            tok.push_back(hex[(v >> (i * 4)) & 0xF]);
        }
    }
    return tok;
}

std::string
extract_session_cookie(const std::string& hdrs)
{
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

bool
is_request_authed(const std::string& hdrs)
{
    {
        std::lock_guard<std::mutex> lock(state_mtx);
        if (global_cfg.auth_pass.empty()) return true;
    }
    std::string sid = extract_session_cookie(hdrs);
    if (sid.empty()) return false;
    std::lock_guard<std::mutex> lock(auth_mtx);
    return active_sessions.count(sid) > 0;
}

bool
is_item_expired(const item_spec& it, const std::string& now_iso)
{
    return it.schedule_mode == "range" && !it.end_dt.empty() && now_iso >= it.end_dt;
}

bool
is_item_active(const item_spec& it, const std::string& now_iso)
{
    if (it.hidden) return false;
    if (it.schedule_mode != "range") return true;
    if (!it.start_dt.empty() && now_iso < it.start_dt) return false;
    if (!it.end_dt.empty() && now_iso >= it.end_dt) return false;
    return true;
}

std::string
escape_json(const std::string& s)
{
    std::string res;
    for (char c : s) {
        if (c == '\\') res += "\\\\";
        else if (c == '"') res += "\\\"";
        else if (c == '\n') res += "\\n";
        else if (c != '\r') res += c;
    }
    return res;
}

std::string
url_decode(const std::string& str)
{
    std::string res;
    for (size_t i = 0; i < str.length(); ++i) {
        if (str[i] == '%' && i + 2 < str.length()) {
            int val = 0;
            std::istringstream is(str.substr(i + 1, 2));
            if (is >> std::hex >> val) {
                res += static_cast<char>(val);
                i += 2;
            } else {
                res += str[i];
            }
        } else if (str[i] == '+') {
            res += ' ';
        } else {
            res += str[i];
        }
    }
    return res;
}

std::string
sanitize_filename(const std::string& base_dir, const std::string& raw)
{
    std::string name = raw;
    size_t slash = name.find_last_of("/\\");
    if (slash != std::string::npos) name = name.substr(slash + 1);

    std::string ext;
    std::string stem = name;
    size_t dot = name.find_last_of('.');
    if (dot != std::string::npos && dot > 0) {
        stem = name.substr(0, dot);
        for (char c : name.substr(dot)) {
            if (std::isalnum(static_cast<unsigned char>(c)) || c == '.') {
                ext += static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
            }
        }
    }

    std::string clean_stem;
    bool has_alnum = false;
    for (char c : stem) {
        if (std::isalnum(static_cast<unsigned char>(c))) {
            clean_stem += c;
            has_alnum = true;
        } else if (c == '_' || c == '-') {
            clean_stem += c;
        } else {
            if (!clean_stem.empty() && clean_stem.back() != '_') clean_stem += '_';
        }
    }
    while (!clean_stem.empty() && clean_stem.front() == '_') clean_stem.erase(clean_stem.begin());
    while (!clean_stem.empty() && clean_stem.back() == '_') clean_stem.pop_back();

    if (ext.empty()) ext = ".bin";

    if (!has_alnum || clean_stem.empty()) {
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
        clean_stem = ts;
        std::error_code ec;
        std::string cand = clean_stem + ext;
        int idx = 1;
        while (fs::exists(base_dir + "uploads/" + cand, ec) && idx < 1000) {
            cand = clean_stem + "_" + std::to_string(idx++) + ext;
        }
        return cand;
    }

    return clean_stem + ext;
}

std::string
guess_mime(const std::string& path)
{
    if (ends_with_icase(path, ".png")) return "image/png";
    if (ends_with_icase(path, ".jpg") || ends_with_icase(path, ".jpeg")) return "image/jpeg";
    if (ends_with_icase(path, ".bmp")) return "image/bmp";
    if (ends_with_icase(path, ".gif")) return "image/gif";
    if (ends_with_icase(path, ".webp")) return "image/webp";
    if (ends_with_icase(path, ".svg")) return "image/svg+xml";
    if (ends_with_icase(path, ".html") || ends_with_icase(path, ".htm")) return "text/html; charset=utf-8";
    if (ends_with_icase(path, ".css")) return "text/css; charset=utf-8";
    if (ends_with_icase(path, ".js")) return "application/javascript; charset=utf-8";
    return "application/octet-stream";
}

std::string
guess_file_kind(const std::string& name)
{
    if (ends_with_icase(name, ".png") || ends_with_icase(name, ".jpg") ||
        ends_with_icase(name, ".jpeg") || ends_with_icase(name, ".gif") ||
        ends_with_icase(name, ".bmp") || ends_with_icase(name, ".webp") ||
        ends_with_icase(name, ".svg")) {
        return "image";
    }
    if (ends_with_icase(name, ".html") || ends_with_icase(name, ".htm")) {
        return "file";
    }
    return "other";
}

std::string
resolve_path(const std::string& base_dir, const std::string& raw)
{
    std::string p = raw;
    for (char& c : p) {
        if (c == '\\') c = '/';
    }
    if (p.empty()) return base_dir;
    if (p[0] == '/' || (p.size() > 1 && p[1] == ':')) return p;
    return base_dir + p;
}

std::string
format_cef_url(const std::string& base_dir, const std::string& type, const std::string& raw)
{
    std::string val = trim_str(raw);
    for (char& c : val) {
        if (c == '\\') c = '/';
    }

    if (type == "file") {
        if (starts_with_icase(val, "file://")) return val;
        std::string full = resolve_path(base_dir, val);
        if (!full.empty() && full[0] == '/') return "file://" + full;
        return "file:///" + full;
    }

    if (starts_with_icase(val, "file://") || starts_with_icase(val, "https://")) {
        return val;
    }
    if (starts_with_icase(val, "http://")) {
        return "https://" + val.substr(7);
    }
    return "https://" + val;
}

void
save_config(const std::string& base_dir, const app_settings& cfg)
{
    std::ofstream out(base_dir + "config.ini", std::ios::trunc);
    out << "port=" << cfg.port << "\n"
        << "width=" << cfg.width << "\n"
        << "height=" << cfg.height << "\n"
        << "background=" << cfg.background << "\n"
        << "auth_user=" << cfg.auth_user << "\n"
        << "auth_pass=" << cfg.auth_pass << "\n"
        << "software_render=" << (cfg.software_render ? 1 : 0) << "\n";
    for (const auto& it : cfg.items) {
        out << "item=" << it.type << "|" << it.x << "|" << it.y << "|"
            << it.w << "|" << it.h << "|" << it.target << "|"
            << (it.schedule_mode.empty() ? "always" : it.schedule_mode) << "|"
            << it.start_dt << "|" << it.end_dt << "|" << it.refresh_min << "|"
            << it.z << "|" << (it.hidden ? 1 : 0) << "\n";
    }
    out.flush();
}

bool
sweep_expired_locked(const std::string& base_dir)
{
    std::string now_iso = current_local_iso_minute();
    bool changed = false;
    for (auto& it : global_cfg.items) {
        if (!it.hidden && is_item_expired(it, now_iso)) {
            it.hidden = true;
            changed = true;
        }
    }
    if (changed) {
        save_config(base_dir, global_cfg);
        prune_expired_requested = true;
    }
    return changed;
}

app_settings
load_config(const std::string& base_dir)
{
    app_settings cfg;
    std::string path = base_dir + "config.ini";
    std::ifstream in(path);

    if (!in.is_open()) {
        cfg.items = {
            {"url",   20,  20, 650, 390, "https://www.google.com",    "always", "", "", 0, 0, false},
            {"file",  690, 20, 650, 390, "demo_local.html",           "always", "", "", 0, 1, false},
            {"image", 20, 430, 650, 390, "background.png",            "always", "", "", 0, 2, false},
            {"url",   690, 430, 650, 390, "https://www.wikipedia.org", "always", "", "", 0, 3, false}
        };
        save_config(base_dir, cfg);
        return cfg;
    }

    std::string line;
    while (std::getline(in, line)) {
        while (!line.empty() && (line.back() == '\r' || line.back() == '\n')) {
            line.pop_back();
        }
        if (line.empty() || line[0] == '#' || line[0] == ';') continue;

        size_t eq = line.find('=');
        if (eq == std::string::npos) continue;

        std::string key = line.substr(0, eq);
        std::string val = line.substr(eq + 1);

        if (key == "port") cfg.port = std::clamp(std::atoi(val.c_str()), 1024, 65535);
        else if (key == "width") cfg.width = std::max(640, std::atoi(val.c_str()));
        else if (key == "height") cfg.height = std::max(480, std::atoi(val.c_str()));
        else if (key == "background") cfg.background = val;
        else if (key == "auth_user") cfg.auth_user = val;
        else if (key == "auth_pass") cfg.auth_pass = val;
        else if (key == "software_render") cfg.software_render = (std::atoi(val.c_str()) != 0);
        else if (key == "item") {
            std::vector<std::string> parts;
            size_t start = 0;
            while (true) {
                size_t pos = val.find('|', start);
                if (pos == std::string::npos) {
                    parts.push_back(val.substr(start));
                    break;
                }
                parts.push_back(val.substr(start, pos - start));
                start = pos + 1;
            }
            if (parts.size() >= 6) {
                item_spec it;
                it.type = parts[0];
                it.x = std::atoi(parts[1].c_str());
                it.y = std::atoi(parts[2].c_str());
                it.w = std::max(16, std::atoi(parts[3].c_str()));
                it.h = std::max(16, std::atoi(parts[4].c_str()));
                it.target = parts[5];
                if (parts.size() >= 7 && !parts[6].empty()) it.schedule_mode = parts[6];
                if (parts.size() >= 8) it.start_dt = parts[7];
                if (parts.size() >= 9) it.end_dt = parts[8];
                if (parts.size() >= 10) it.refresh_min = std::max(0, std::atoi(parts[9].c_str()));
                if (parts.size() >= 11) it.z = std::atoi(parts[10].c_str());
                if (parts.size() >= 12) it.hidden = (std::atoi(parts[11].c_str()) != 0);
                cfg.items.push_back(it);
            }
        }
    }

    return cfg;
}

std::string
serialize_state_json(const app_settings& cfg)
{
    std::ostringstream ss;
    ss << "{\"width\":" << cfg.width
       << ",\"height\":" << cfg.height
       << ",\"background\":\"" << escape_json(cfg.background) << "\""
       << ",\"items\":[";
    for (size_t i = 0; i < cfg.items.size(); ++i) {
        const auto& it = cfg.items[i];
        ss << "{\"type\":\"" << escape_json(it.type) << "\""
           << ",\"x\":" << it.x
           << ",\"y\":" << it.y
           << ",\"w\":" << it.w
           << ",\"h\":" << it.h
           << ",\"target\":\"" << escape_json(it.target) << "\""
           << ",\"schedule_mode\":\"" << escape_json(it.schedule_mode) << "\""
           << ",\"start_dt\":\"" << escape_json(it.start_dt) << "\""
           << ",\"end_dt\":\"" << escape_json(it.end_dt) << "\""
           << ",\"refresh_min\":" << it.refresh_min
           << ",\"z\":" << it.z
           << ",\"hidden\":" << (it.hidden ? "true" : "false") << "}";
        if (i + 1 < cfg.items.size()) ss << ",";
    }
    ss << "]}";
    return ss.str();
}

std::string
serialize_files_json(const std::string& base_dir)
{
    struct file_info {
        std::string name;
        std::string path;
        std::string kind;
        uintmax_t size;
        int w;
        int h;
    };
    std::vector<file_info> list;
    std::error_code ec;
    fs::path dir = fs::path(base_dir) / "uploads";
    if (fs::exists(dir, ec) && fs::is_directory(dir, ec)) {
        for (const auto& entry : fs::directory_iterator(dir, ec)) {
            if (ec) break;
            if (!entry.is_regular_file(ec)) continue;
            std::string fname = entry.path().filename().string();
            uintmax_t fsz = entry.file_size(ec);
            if (ec) fsz = 0;
            std::string kind = guess_file_kind(fname);
            int iw = 0, ih = 0, ic = 0;
            if (kind == "image") {
                std::string full = entry.path().string();
                if (!stbi_info(full.c_str(), &iw, &ih, &ic)) {
                    iw = 0;
                    ih = 0;
                }
            }
            list.push_back({fname, "uploads/" + fname, kind, fsz, iw, ih});
        }
    }
    std::sort(list.begin(), list.end(), [](const file_info& a, const file_info& b) {
        return a.name < b.name;
    });

    std::ostringstream ss;
    ss << "[";
    for (size_t i = 0; i < list.size(); ++i) {
        ss << "{\"name\":\"" << escape_json(list[i].name) << "\""
           << ",\"path\":\"" << escape_json(list[i].path) << "\""
           << ",\"kind\":\"" << list[i].kind << "\""
           << ",\"size\":" << list[i].size
           << ",\"w\":" << list[i].w
           << ",\"h\":" << list[i].h << "}";
        if (i + 1 < list.size()) ss << ",";
    }
    ss << "]";
    return ss.str();
}

std::string
get_admin_html()
{
    std::string html;
    html.reserve(38000);

    html += R"html(<!DOCTYPE html>
<html lang="ru">
<head>
<meta charset="utf-8">
<title>Управление панелью</title>
<style>
  * { box-sizing: border-box; }
  html, body {
    margin: 0; padding: 0; width: 100vw; height: 100vh;
    overflow: hidden; background: #0e1013; color: #e4e4e4;
    font-family: Tahoma, Arial, sans-serif; font-size: 13px;
  }
  #stage {
    position: relative; width: 100vw; height: 100vh;
    z-index: 1; isolation: isolate;
    background-color: #242830; background-size: 100% 100%;
    background-position: center; overflow: hidden; user-select: none;
  }
  .toolbar {
    position: fixed; top: 10px; right: 12px; z-index: 100;
    display: flex; gap: 6px; align-items: center; flex-wrap: wrap;
    background: rgba(24, 27, 32, 0.90); border: 1px solid #444b57;
    padding: 6px 10px; border-radius: 6px; backdrop-filter: blur(6px);
    box-shadow: 0 4px 16px rgba(0,0,0,0.5);
  }
  button {
    padding: 5px 10px; background: #353b45; color: #fff;
    border: 1px solid #5a6270; border-radius: 3px; cursor: pointer; font-size: 12px;
  }
  button:hover { background: #454d59; }
  button.primary { background: #2d6da3; border-color: #4b8ec7; font-weight: bold; }
  button.primary:hover { background: #377db8; }
  button.primary.dirty { background: #2c8a4b; border-color: #52c979; }
  button.primary.dirty:hover { background: #34a158; }
  button.warn { background: #b87a14; border-color: #e09c2b; font-weight: bold; }
  button.warn:hover { background: #cc8918; }
  button.danger { background: #8a2c2c; border-color: #b84242; }
  button.danger:hover { background: #a83535; }
  button.sm { padding: 3px 7px; font-size: 11px; }
  .edit-only, .auth-only { display: none; }
  .authed .auth-only { display: inline-block; }
  .editing .edit-only { display: inline-block; }
  #status { font-size: 12px; color: #7cd992; margin-right: 4px; }
)html";

    html += R"html(
  .blk { position: absolute; overflow: hidden; }
  .blk.sched-off { opacity: 0.35; }
  body:not(.editing) .blk.sched-off { display: none; }
  .blk iframe, .blk img {
    width: 100%; height: 100%; border: 0; display: block; object-fit: fill;
  }
  .prev-ph {
    position: absolute; inset: 0; display: flex; align-items: center; justify-content: center;
    padding: 12px; text-align: center; background: #1a1e24; color: #9aa6b8;
    font-family: Consolas, monospace; font-size: 12px; word-break: break-all;
  }
  body.dragging iframe { pointer-events: none; }
  .blk .overlay {
    display: none; pointer-events: none;
    position: absolute; inset: 0; z-index: 5;
    border: 2px dashed #5aa2e0; background: rgba(20, 30, 45, 0.14);
    cursor: move;
  }
  .editing .blk .overlay { display: block; pointer-events: auto; }
  .editing .blk:hover .overlay { border-color: #f0b429; background: rgba(240, 180, 41, 0.16); }
  .blk .rsz {
    display: none; position: absolute; right: 0; bottom: 0; width: 14px; height: 14px;
    background: #f0b429; cursor: nwse-resize; z-index: 6;
  }
  .editing .blk .rsz { display: block; }

  #lib-drawer {
    display: none; position: fixed; top: 0; left: 0; bottom: 0; width: 340px; max-width: 90vw;
    z-index: 150; background: rgba(22, 26, 32, 0.96); border-right: 1px solid #444b57;
    box-shadow: 6px 0 24px rgba(0,0,0,0.65); backdrop-filter: blur(6px);
    flex-direction: column; padding: 12px; gap: 10px; user-select: none;
  }
  #lib-drawer.open { display: flex; }
  .drawer-hdr {
    display: flex; justify-content: space-between; align-items: center;
    border-bottom: 1px solid #353b45; padding-bottom: 8px; font-weight: bold;
  }
  .tabs { display: flex; gap: 6px; }
  .tab-btn { flex: 1; background: #262b33; border-color: #444b57; text-align: center; }
  .tab-btn.active { background: #2d6da3; border-color: #4b8ec7; font-weight: bold; }
  .drop-zone {
    border: 2px dashed #4f647d; border-radius: 5px; padding: 10px; text-align: center;
    background: #14181f; color: #b8c6d8; font-size: 12px; cursor: pointer;
  }
  .drop-zone:hover, .drop-zone.over { border-color: #f0b429; background: #1e2530; color: #fff; }
  .lib-hint { font-size: 11px; color: #8f99a8; }
  .lib-list {
    display: flex; flex-direction: column; gap: 7px;
    flex: 1; overflow-y: auto; padding-right: 2px;
  }
)html";

    html += R"html(
  .lib-row {
    display: flex; align-items: center; justify-content: space-between; gap: 8px;
    background: #14171c; border: 1px solid #323842; border-radius: 4px; padding: 7px 8px;
  }
  .lib-row.draggable { cursor: grab; }
  .lib-row.draggable:hover { border-color: #5aa2e0; background: #1a2029; }
  .lib-row.draggable:active { cursor: grabbing; }
  .lib-info { display: flex; align-items: center; gap: 8px; min-width: 0; flex: 1; }
  .lib-thumb {
    width: 46px; height: 34px; object-fit: cover; border-radius: 2px;
    border: 1px solid #3a414d; background: #0e1013; flex-shrink: 0;
    display: flex; align-items: center; justify-content: center; font-size: 17px;
    pointer-events: none;
  }
  .lib-meta { min-width: 0; flex: 1; }
  .lib-title {
    font-family: Consolas, monospace; font-size: 12px; color: #fff;
    overflow: hidden; text-overflow: ellipsis; white-space: nowrap;
  }
  .lib-sub { font-size: 11px; color: #9aa3b2; margin-top: 3px; display: flex; gap: 5px; flex-wrap: wrap; align-items: center; }
  .badge {
    display: inline-block; padding: 1px 5px; border-radius: 3px;
    font-size: 10px; font-weight: bold; background: #2e3642; color: #d6deeb;
  }
  .badge.exp { background: #733128; color: #ffd4cc; }
  .badge.hid { background: #5c4918; color: #ffe4a3; }
  .badge.ok  { background: #1e5232; color: #baf2ce; }
  .lib-acts { display: flex; gap: 4px; flex-shrink: 0; }
  .empty-note { color: #8c95a3; text-align: center; padding: 24px 8px; font-size: 12px; }

  #drag-ghost {
    display: none; position: fixed; z-index: 400; pointer-events: none;
    background: rgba(29, 36, 46, 0.94); border: 2px solid #f0b429; border-radius: 5px;
    padding: 6px 10px; box-shadow: 0 8px 24px rgba(0,0,0,0.7);
    color: #fff; font-size: 12px; align-items: center; gap: 8px; max-width: 260px;
  }
  #drag-ghost.active { display: flex; }
  #drag-ghost img { width: 38px; height: 28px; object-fit: cover; border-radius: 2px; }
)html";

    html += R"html(
  .modal-bg {
    display: none; position: fixed; inset: 0; z-index: 200;
    background: rgba(0, 0, 0, 0.65); align-items: center; justify-content: center;
  }
  .modal-bg.open { display: flex; }
  .modal {
    width: 430px; max-width: 94vw; max-height: 88vh; overflow-y: auto;
    background: #1e2228; border: 1px solid #48505e;
    border-radius: 6px; padding: 14px 16px; display: flex; flex-direction: column; gap: 10px;
    box-shadow: 0 8px 28px rgba(0,0,0,0.7);
  }
  .modal-hdr {
    display: flex; justify-content: space-between; align-items: center;
    border-bottom: 1px solid #353b45; padding-bottom: 8px; font-weight: bold;
  }
  .row { display: flex; gap: 8px; align-items: center; }
  .row label { width: 112px; color: #bbb; font-size: 12px; flex-shrink: 0; }
  input[type="text"], input[type="password"], input[type="number"], select {
    flex: 1; padding: 5px 7px; background: #121418; color: #fff;
    border: 1px solid #4d5563; border-radius: 2px; font-family: Consolas, monospace; font-size: 12px;
    min-width: 0;
  }
  .num { width: 72px; flex: none !important; }
  .dt-inp { cursor: pointer; }
  .modal-foot {
    display: flex; justify-content: space-between; align-items: center; gap: 8px;
    margin-top: 6px; border-top: 1px solid #353b45; padding-top: 10px;
  }
  .err { color: #ff6b6b; font-size: 12px; min-height: 16px; }

  #cal-bg {
    display: none; position: fixed; inset: 0; z-index: 300;
    background: rgba(0, 0, 0, 0.55); align-items: center; justify-content: center;
  }
  #cal-bg.open { display: flex; }
  .cal-box {
    width: 300px; background: #1b1f25; border: 1px solid #556070;
    border-radius: 6px; padding: 12px; box-shadow: 0 10px 30px rgba(0,0,0,0.8);
    display: flex; flex-direction: column; gap: 10px;
  }
  .cal-top { display: flex; justify-content: space-between; align-items: center; font-weight: bold; }
  .cal-grid { display: grid; grid-template-columns: repeat(7, 1fr); gap: 3px; text-align: center; }
  .cal-dow { font-size: 11px; color: #8d97a6; padding: 4px 0; }
  .cal-day {
    padding: 6px 0; border-radius: 3px; cursor: pointer; font-size: 12px;
    background: #252a33; border: 1px solid transparent; color: #e4e4e4;
  }
  .cal-day:hover { background: #363e4b; border-color: #5a6678; }
  .cal-day.today { border-color: #f0b429; }
  .cal-day.sel { background: #2d6da3; color: #fff; font-weight: bold; border-color: #63aef0; }
  .cal-time { display: flex; gap: 6px; align-items: center; justify-content: center; }
  .cal-time select { flex: none; width: 68px; text-align: center; }
  .cal-foot { display: flex; justify-content: space-between; gap: 6px; padding-top: 6px; border-top: 1px solid #353b45; }
</style>
</head>
<body>
  <div class="toolbar">
    <span id="status"></span>
    <button class="edit-only" onclick="add_item('url')">+ Ссылка</button>
    <button class="edit-only" onclick="trigger_upload()">Загрузить</button>
    <button class="edit-only" onclick="toggle_library()">Библиотека<span id="lib-cnt"></span></button>
    <button class="edit-only" onclick="open_screen_modal()">Фон / Экран</button>
    <button id="save-btn" class="primary edit-only" onclick="apply_state()">Сохранить</button>
    <button id="toggle-btn" class="warn" onclick="on_edit_click()">Редактировать</button>
    <button class="danger auth-only" onclick="reboot_pc()">Перезагрузить ПК</button>
    <button class="auth-only" onclick="do_logout()">Выйти</button>
  </div>
  <input type="file" id="global-upload" multiple accept="image/*,.html,.htm" style="display:none">
  <div id="lib-drawer"></div>
  <div id="drag-ghost"></div>
  <div id="stage"></div>
  <div id="modal-bg" class="modal-bg" onclick="if(event.target===this) close_modal()">
    <div class="modal" id="modal-box"></div>
  </div>
  <div id="cal-bg" onclick="if(event.target===this) close_calendar()">
    <div class="cal-box" id="cal-box"></div>
  </div>
)html";

    html += R"html(
<script>
  let state = { width: 1360, height: 840, background: 'background.png', items: [] };
  let edit_mode = false;
  let is_authed = false;
  let server_files = [];
  let lib_open = false;
  let lib_tab = 'files';
  let has_unsaved = false;
  let prev_tick = 0;

  const MONTHS_RU = [
    'Январь','Февраль','Март','Апрель','Май','Июнь',
    'Июль','Август','Сентябрь','Октябрь','Ноябрь','Декабрь'
  ];

  function sx() { return window.innerWidth / state.width; }
  function sy() { return window.innerHeight / state.height; }

  function set_dirty(flag) {
    has_unsaved = !!flag;
    const btn = document.getElementById('save-btn');
    if (!btn) return;
    btn.classList.toggle('dirty', has_unsaved);
    btn.textContent = has_unsaved ? 'Сохранить *' : 'Сохранить';
  }

  function esc_html(s) {
    return String(s || '').replace(/&/g,'&amp;').replace(/</g,'&lt;').replace(/>/g,'&gt;').replace(/"/g,'&quot;');
  }

  function media_url(path) {
    if (!path) return '';
    if (path.startsWith('http://') || path.startsWith('https://')) return path;
    return '/media/' + encodeURIComponent(path).replace(/%2F/g, '/');
  }

  function now_iso_minute() {
    const d = new Date();
    const p = (n) => String(n).padStart(2, '0');
    return `${d.getFullYear()}-${p(d.getMonth()+1)}-${p(d.getDate())}T${p(d.getHours())}:${p(d.getMinutes())}`;
  }

  function fmt_dt_ru(iso) {
    if (!iso || iso.length < 16) return '';
    const m = iso.match(/^(\d{4})-(\d{2})-(\d{2})T(\d{2}):(\d{2})/);
    if (!m) return iso;
    return `${m[3]}.${m[2]}.${m[1]} ${m[4]}:${m[5]}`;
  }

  function fmt_size(bytes) {
    if (bytes < 1024) return bytes + ' Б';
    if (bytes < 1024 * 1024) return (bytes / 1024).toFixed(1) + ' КБ';
    return (bytes / (1024 * 1024)).toFixed(2) + ' МБ';
  }

  function is_expired(it) {
    return it.schedule_mode === 'range' && !!it.end_dt && now_iso_minute() >= it.end_dt;
  }

  function is_active(it) {
    if (it.hidden) return false;
    if (it.schedule_mode !== 'range') return true;
    const now = now_iso_minute();
    if (it.start_dt && now < it.start_dt) return false;
    if (it.end_dt && now >= it.end_dt) return false;
    return true;
  }

  function show_status(msg) {
    const st = document.getElementById('status');
    st.textContent = msg;
    setTimeout(() => { if (st.textContent === msg) st.textContent = ''; }, 2500);
  }

  function update_lib_badge() {
    const cnt = state.items.filter(x => x.hidden).length;
    const el = document.getElementById('lib-cnt');
    if (el) el.textContent = cnt > 0 ? ` (${cnt})` : '';
  }

  function sync_auth_ui() {
    document.body.classList.toggle('authed', is_authed);
    if (!is_authed && edit_mode) {
      edit_mode = false;
      document.body.classList.remove('editing');
      document.getElementById('toggle-btn').textContent = 'Редактировать';
      close_library();
      close_modal();
    }
  }
)html";

    html += R"html(
  async function check_auth() {
    const r = await fetch('/api/auth');
    if (r.ok) {
      const data = await r.json();
      is_authed = !!data.authenticated;
      sync_auth_ui();
    }
  }

  function on_edit_click() {
    if (!is_authed) { open_login_modal(); return; }
    edit_mode = !edit_mode;
    document.body.classList.toggle('editing', edit_mode);
    document.getElementById('toggle-btn').textContent = edit_mode ? 'Готово' : 'Редактировать';
    if (!edit_mode) { close_library(); close_modal(); }
  }

  function open_login_modal() {
    const box = document.getElementById('modal-box');
    box.innerHTML = `
      <div class="modal-hdr">
        <span>Авторизация администратора</span>
        <button onclick="close_modal()">✕</button>
      </div>
      <form onsubmit="event.preventDefault();submit_login();" style="display:flex;flex-direction:column;gap:10px;">
        <div class="row"><label>Логин:</label><input type="text" id="l-user" value="admin" autocomplete="username"></div>
        <div class="row"><label>Пароль:</label><input type="password" id="l-pass" autocomplete="current-password"></div>
        <div class="err" id="l-err"></div>
        <div class="modal-foot">
          <button type="button" onclick="close_modal()">Отмена</button>
          <button type="submit" class="primary">Войти</button>
        </div>
      </form>
    `;
    document.getElementById('modal-bg').classList.add('open');
    setTimeout(() => { const el = document.getElementById('l-pass'); if (el) el.focus(); }, 30);
  }

  async function submit_login() {
    const u = document.getElementById('l-user').value;
    const p = document.getElementById('l-pass').value;
    const r = await fetch('/api/login', {
      method: 'POST',
      body: 'user=' + encodeURIComponent(u) + '\npass=' + encodeURIComponent(p)
    });
    if (r.ok) {
      is_authed = true;
      sync_auth_ui();
      close_modal();
      edit_mode = true;
      document.body.classList.add('editing');
      document.getElementById('toggle-btn').textContent = 'Готово';
      show_status('Вход выполнен');
    } else {
      document.getElementById('l-err').textContent = 'Неверный логин или пароль';
    }
  }

  async function do_logout() {
    await fetch('/api/logout', { method: 'POST' });
    is_authed = false;
    sync_auth_ui();
    show_status('Вы вышли из системы');
  }

  async function load_state() {
    const r = await fetch('/api/state');
    state = await r.json();
    set_dirty(false);
    render_stage();
  }

  async function fetch_server_files() {
    const r = await fetch('/api/files');
    if (r.status === 401) { is_authed = false; sync_auth_ui(); return []; }
    if (r.ok) { server_files = await r.json(); return server_files; }
    return [];
  }

  function fit_natural_size(nw, nh) {
    let w = Math.max(16, Math.round(nw || 420));
    let h = Math.max(16, Math.round(nh || 300));
    if (w > state.width || h > state.height) {
      const k = Math.min(state.width / w, state.height / h);
      w = Math.max(16, Math.round(w * k));
      h = Math.max(16, Math.round(h * k));
    }
    return { w, h };
  }

  function get_image_dims(rel_path, known_w, known_h) {
    return new Promise((resolve) => {
      if (known_w > 0 && known_h > 0) { resolve(fit_natural_size(known_w, known_h)); return; }
      const img = new Image();
      img.onload = () => resolve(fit_natural_size(img.naturalWidth, img.naturalHeight));
      img.onerror = () => resolve({ w: 420, h: 300 });
      img.src = media_url(rel_path);
    });
  }
)html";

    html += R"html(
  async function upload_single_file(file) {
    const r = await fetch('/api/upload?name=' + encodeURIComponent(file.name), {
      method: 'POST', body: file
    });
    if (r.status === 401) { is_authed = false; sync_auth_ui(); open_login_modal(); return null; }
    if (r.ok) { const data = await r.json(); return data.path; }
    return null;
  }

  async function upload_to_library(file_list) {
    const arr = Array.from(file_list || []);
    if (arr.length === 0) return;
    show_status('Загрузка...');
    let ok_cnt = 0;
    for (const f of arr) {
      const p = await upload_single_file(f);
      if (p) ok_cnt++;
    }
    if (ok_cnt > 0) {
      show_status(ok_cnt === 1 ? 'Файл загружен в Библиотеку' : `Загружено файлов: ${ok_cnt}`);
      await open_library('files');
    } else {
      show_status('Ошибка загрузки');
    }
  }

  function trigger_upload() {
    const inp = document.getElementById('global-upload');
    inp.value = '';
    inp.click();
  }

  document.getElementById('global-upload').onchange = (e) => upload_to_library(e.target.files);

  function add_item(type) {
    const def = type === 'url' ? 'https://example.com' : (type === 'file' ? 'demo_local.html' : 'background.png');
    const max_z = state.items.reduce((m, x) => Math.max(m, x.z || 0), 0);
    state.items.push({
      type, x: 60, y: 60, w: 420, h: 300, target: def,
      schedule_mode: 'always', start_dt: '', end_dt: '',
      refresh_min: 0, z: max_z + 1, hidden: false
    });
    render_stage();
    set_dirty(true);
    open_item_modal(state.items.length - 1);
  }

  async function delete_file_api(rel_path) {
    if (!rel_path || !rel_path.startsWith('uploads/')) return;
    const r = await fetch('/api/delete_file', {
      method: 'POST', body: 'path=' + encodeURIComponent(rel_path)
    });
    if (r.status === 401) { is_authed = false; sync_auth_ui(); open_login_modal(); }
  }

  function hide_item(i) {
    const it = state.items[i];
    if (!it) return;
    it.hidden = true;
    close_modal();
    render_stage();
    if (lib_open) render_library();
    set_dirty(true);
    show_status('Скрыто (нажмите «Сохранить»)');
  }

  function delete_hidden_item(i) {
    if (!state.items[i]) return;
    state.items.splice(i, 1);
    render_stage();
    if (lib_open) render_library();
    set_dirty(true);
    show_status('Удалено (нажмите «Сохранить»)');
  }

  async function delete_server_file_now(rel_path) {
    await delete_file_api(rel_path);
    const had_refs = state.items.some(x => x.target === rel_path);
    if (had_refs) {
      state.items = state.items.filter(x => x.target !== rel_path);
      render_stage();
      set_dirty(true);
    }
    await fetch_server_files();
    if (lib_open) render_library();
    show_status(had_refs ? 'Файл удалён (нажмите «Сохранить»)' : 'Файл удалён');
  }
)html";

    html += R"html(
  function update_block_geom(i) {
    const el = document.getElementById('blk-' + i);
    const it = state.items[i];
    if (!el || !it) return;
    el.style.left = Math.round(it.x * sx()) + 'px';
    el.style.top = Math.round(it.y * sy()) + 'px';
    el.style.width = Math.round(it.w * sx()) + 'px';
    el.style.height = Math.round(it.h * sy()) + 'px';
    el.style.zIndex = String(it.z || 0);
    el.classList.toggle('sched-off', !is_active(it));
  }

  function render_stage() {
    const st = document.getElementById('stage');
    st.style.backgroundImage = state.background ? `url('${media_url(state.background)}')` : 'none';
    st.innerHTML = '';
    update_lib_badge();

    state.items.forEach((it, i) => {
      if (it.hidden) return;
      const el = document.createElement('div');
      el.id = 'blk-' + i;
      el.className = 'blk' + (is_active(it) ? '' : ' sched-off');
      el.style.left = Math.round(it.x * sx()) + 'px';
      el.style.top = Math.round(it.y * sy()) + 'px';
      el.style.width = Math.round(it.w * sx()) + 'px';
      el.style.height = Math.round(it.h * sy()) + 'px';
      el.style.zIndex = String(it.z || 0);

      if (it.type === 'image') {
        const img = document.createElement('img');
        img.src = media_url(it.target);
        el.appendChild(img);
      } else if (it.type === 'url') {
        const ph = document.createElement('div');
        ph.className = 'prev-ph';
        ph.textContent = has_unsaved ? ('Нажмите «Сохранить» для превью: ' + it.target) : ('Загрузка с экрана: ' + it.target);
        el.appendChild(ph);
        const img = document.createElement('img');
        img.className = 'live-prev';
        img.dataset.idx = String(i);
        img.alt = it.target;
        img.style.opacity = '0';
        img.onload = () => { img.style.opacity = '1'; ph.style.display = 'none'; };
        img.src = '/api/preview?idx=' + i + '&t=' + Date.now();
        el.appendChild(img);
      } else {
        const ifr = document.createElement('iframe');
        ifr.src = media_url(it.target);
        ifr.setAttribute('allowfullscreen', '');
        ifr.setAttribute('allow', 'fullscreen; autoplay');
        el.appendChild(ifr);
      }

      const ov = document.createElement('div');
      ov.className = 'overlay';
      ov.title = 'Перетаскивайте за любое место; двойной клик — настройки';

      const start_drag = (e, is_rsz) => {
        if (!edit_mode || e.button !== 0) return;
        e.stopPropagation();
        const startX = e.clientX, startY = e.clientY;
        const ox = it.x, oy = it.y, ow = it.w, oh = it.h;
        let dragging = false;

        window.onmousemove = (me) => {
          if (!dragging && Math.abs(me.clientX - startX) < 3 && Math.abs(me.clientY - startY) < 3) return;
          if (!dragging) { dragging = true; document.body.classList.add('dragging'); }
          const dx = Math.round((me.clientX - startX) / sx());
          const dy = Math.round((me.clientY - startY) / sy());
          if (is_rsz) {
            it.w = Math.max(16, Math.min(state.width - it.x, ow + dx));
            it.h = Math.max(16, Math.min(state.height - it.y, oh + dy));
          } else {
            it.x = Math.max(0, Math.min(state.width - it.w, ox + dx));
            it.y = Math.max(0, Math.min(state.height - it.h, oy + dy));
          }
          update_block_geom(i);
        };
        window.onmouseup = () => {
          document.body.classList.remove('dragging');
          window.onmousemove = null;
          window.onmouseup = null;
          if (dragging) set_dirty(true);
        };
      };

      ov.onmousedown = (e) => start_drag(e, false);
      ov.ondblclick = (e) => { if (!edit_mode) return; e.stopPropagation(); open_item_modal(i); };

      const rsz = document.createElement('div');
      rsz.className = 'rsz';
      rsz.onmousedown = (e) => start_drag(e, true);

      el.appendChild(ov);
      el.appendChild(rsz);
      st.appendChild(el);
    });
  }
)html";

    html += R"html(
  async function toggle_library() {
    if (lib_open) close_library();
    else await open_library(lib_tab);
  }

  async function open_library(tab) {
    if (tab) lib_tab = tab;
    lib_open = true;
    await fetch_server_files();
    render_library();
    document.getElementById('lib-drawer').classList.add('open');
  }

  function close_library() {
    lib_open = false;
    document.getElementById('lib-drawer').classList.remove('open');
  }

  function start_lib_drag(e, mode, payload) {
    if (!edit_mode || e.button !== 0) return;
    if (e.target.closest('button')) return;
    e.preventDefault();

    const startX = e.clientX, startY = e.clientY;
    const drawer = document.getElementById('lib-drawer');
    const ghost = document.getElementById('drag-ghost');
    let dragging = false;

    window.onmousemove = (me) => {
      if (!dragging && Math.abs(me.clientX - startX) < 5 && Math.abs(me.clientY - startY) < 5) return;
      if (!dragging) {
        dragging = true;
        document.body.classList.add('dragging');
        if (mode === 'file') {
          const f = server_files[payload];
          const icon = f.kind === 'image' ? `<img src="${media_url(f.path)}">` : '<span>📄</span>';
          const dims = (f.w > 0 && f.h > 0) ? ` (${f.w}×${f.h})` : '';
          ghost.innerHTML = `${icon}<span style="overflow:hidden;text-overflow:ellipsis;white-space:nowrap;">${esc_html(f.name)}${dims}</span>`;
        } else {
          const it = state.items[payload];
          const icon = it.type === 'image' ? `<img src="${media_url(it.target)}">` : `<span>${it.type==='url'?'🌐':'📄'}</span>`;
          ghost.innerHTML = `${icon}<span style="overflow:hidden;text-overflow:ellipsis;white-space:nowrap;">${esc_html(it.target)}</span>`;
        }
        ghost.classList.add('active');
      }
      ghost.style.left = (me.clientX + 12) + 'px';
      ghost.style.top = (me.clientY + 12) + 'px';
    };

    window.onmouseup = async (me) => {
      window.onmousemove = null;
      window.onmouseup = null;
      document.body.classList.remove('dragging');
      ghost.classList.remove('active');
      if (!dragging) return;

      const drect = drawer.getBoundingClientRect();
      if (me.clientX <= drect.right) return;

      const dropX = Math.round(me.clientX / sx());
      const dropY = Math.round(me.clientY / sy());
      const max_z = state.items.reduce((m, x) => Math.max(m, x.z || 0), 0);

      if (mode === 'file') {
        const f = server_files[payload];
        if (!f || (f.kind !== 'image' && f.kind !== 'file')) return;
        let w = 420, h = 300;
        if (f.kind === 'image') {
          const d = await get_image_dims(f.path, f.w, f.h);
          w = d.w; h = d.h;
        }
        const x = Math.max(0, Math.min(state.width - w, Math.round(dropX - w / 2)));
        const y = Math.max(0, Math.min(state.height - h, Math.round(dropY - h / 2)));
        state.items.push({
          type: f.kind === 'image' ? 'image' : 'file',
          x, y, w, h, target: f.path,
          schedule_mode: 'always', start_dt: '', end_dt: '',
          refresh_min: 0, z: max_z + 1, hidden: false
        });
        render_stage();
        if (lib_open) render_library();
        set_dirty(true);
        show_status('Добавлено (нажмите «Сохранить»)');
      } else {
        const it = state.items[payload];
        if (!it) return;
        it.hidden = false;
        if (is_expired(it)) { it.schedule_mode = 'always'; it.end_dt = ''; }
        it.z = max_z + 1;
        it.x = Math.max(0, Math.min(state.width - it.w, Math.round(dropX - it.w / 2)));
        it.y = Math.max(0, Math.min(state.height - it.h, Math.round(dropY - it.h / 2)));
        render_stage();
        if (lib_open) render_library();
        set_dirty(true);
        show_status('На экране (нажмите «Сохранить»)');
      }
    };
  }
)html";

    html += R"html(
  function render_library() {
    const drawer = document.getElementById('lib-drawer');
    const hidden_entries = [];
    state.items.forEach((it, idx) => { if (it.hidden) hidden_entries.push({ it, idx }); });

    let body_html = '';
    if (lib_tab === 'files') {
      const rows = server_files.length === 0
        ? '<div class="empty-note">Загрузите HTML или изображения выше, затем перетащите их на экран.</div>'
        : server_files.map((f, fidx) => {
            const on_screen = state.items.some(x => !x.hidden && x.target === f.path);
            const in_hidden = state.items.some(x => x.hidden && x.target === f.path);
            const st_badge = on_screen
              ? '<span class="badge ok">На экране</span>'
              : (in_hidden ? '<span class="badge hid">Скрыт</span>' : '<span class="badge">Свободен</span>');
            const thumb = f.kind === 'image'
              ? `<img class="lib-thumb" src="${media_url(f.path)}" alt="">`
              : `<div class="lib-thumb">${f.kind === 'file' ? '📄' : '📦'}</div>`;
            const dims = (f.kind === 'image' && f.w > 0 && f.h > 0) ? `<span>${f.w}×${f.h}</span>` : '';
            const can_drag = (f.kind === 'image' || f.kind === 'file');
            const ep = f.path.replace(/\\/g, '\\\\').replace(/'/g, "\\'");
            return `
              <div class="lib-row${can_drag?' draggable':''}" ${can_drag ? `onmousedown="start_lib_drag(event,'file',${fidx})"` : ''} title="${can_drag ? 'Перетащите на экран' : ''}">
                <div class="lib-info">
                  ${thumb}
                  <div class="lib-meta">
                    <div class="lib-title" title="${esc_html(f.path)}">${esc_html(f.name)}</div>
                    <div class="lib-sub">${st_badge}${dims}<span>${fmt_size(f.size)}</span></div>
                  </div>
                </div>
                <div class="lib-acts">
                  <button class="danger sm" onclick="delete_server_file_now('${ep}')" title="Удалить файл с сервера">✕</button>
                </div>
              </div>`;
          }).join('');

      body_html = `
        <div id="lib-drop-zone" class="drop-zone" onclick="trigger_upload()">
          + Загрузить HTML / картинки / GIF<br>
          <span style="font-size:11px;color:#8996a8;">или перетащите файлы с ПК сюда</span>
        </div>
        <div class="lib-hint">Перетащите файл мышкой из списка на экран:</div>
        <div class="lib-list">${rows}</div>`;
    } else {
      const rows = hidden_entries.length === 0
        ? '<div class="empty-note">Скрытых и завершённых по времени элементов пока нет.</div>'
        : hidden_entries.map(({ it, idx }) => {
            const exp = is_expired(it);
            const status_badge = exp ? '<span class="badge exp">Истёк срок</span>' : '<span class="badge hid">Скрыт</span>';
            const type_lbl = it.type === 'url' ? 'URL' : (it.type === 'file' ? 'HTML' : 'IMG');
            const thumb = it.type === 'image'
              ? `<img class="lib-thumb" src="${media_url(it.target)}" alt="">`
              : `<div class="lib-thumb">${it.type === 'url' ? '🌐' : '📄'}</div>`;
            const sched = it.schedule_mode === 'range'
              ? `<span>${fmt_dt_ru(it.start_dt) || '…'} — ${fmt_dt_ru(it.end_dt) || '…'}</span>` : '';
            return `
              <div class="lib-row draggable" onmousedown="start_lib_drag(event,'hidden',${idx})" title="Перетащите обратно на экран">
                <div class="lib-info">
                  ${thumb}
                  <div class="lib-meta">
                    <div class="lib-title" title="${esc_html(it.target)}">${esc_html(it.target)}</div>
                    <div class="lib-sub"><span class="badge">${type_lbl}</span>${status_badge}${sched}</div>
                  </div>
                </div>
                <div class="lib-acts">
                  <button class="sm" onclick="open_item_modal(${idx})" title="Настройки">⚙</button>
                  <button class="danger sm" onclick="delete_hidden_item(${idx})" title="Удалить элемент">✕</button>
                </div>
              </div>`;
          }).join('');

      body_html = `
        <div class="lib-hint">Перетащите скрытый элемент мышкой обратно на экран:</div>
        <div class="lib-list">${rows}</div>`;
    }

    drawer.innerHTML = `
      <div class="drawer-hdr"><span>Библиотека</span><button class="sm" onclick="close_library()">✕</button></div>
      <div class="tabs">
        <button class="tab-btn${lib_tab==='files'?' active':''}" onclick="open_library('files')">Файлы (${server_files.length})</button>
        <button class="tab-btn${lib_tab==='hidden'?' active':''}" onclick="open_library('hidden')">Скрытые (${hidden_entries.length})</button>
      </div>
      ${body_html}`;

    const dz = document.getElementById('lib-drop-zone');
    if (dz) {
      dz.ondragover = (e) => { e.preventDefault(); dz.classList.add('over'); };
      dz.ondragleave = () => dz.classList.remove('over');
      dz.ondrop = (e) => {
        e.preventDefault(); dz.classList.remove('over');
        if (e.dataTransfer && e.dataTransfer.files && e.dataTransfer.files.length > 0) upload_to_library(e.dataTransfer.files);
      };
    }
  }
)html";

    html += R"html(
  function close_modal() {
    close_calendar();
    document.getElementById('modal-bg').classList.remove('open');
  }

  function set_z_front(i) {
    const it = state.items[i];
    if (!it) return;
    const max_z = state.items.reduce((m, x) => Math.max(m, x.z || 0), 0);
    it.z = max_z + 1;
    const inp = document.getElementById('m-z');
    if (inp) inp.value = it.z;
    update_block_geom(i);
    set_dirty(true);
  }

  function set_z_back(i) {
    const it = state.items[i];
    if (!it) return;
    const min_z = state.items.reduce((m, x) => Math.min(m, x.z || 0), 0);
    it.z = min_z - 1;
    const inp = document.getElementById('m-z');
    if (inp) inp.value = it.z;
    update_block_geom(i);
    set_dirty(true);
  }

  let cal_state = { year: 2026, month: 0, day: 1, hour: 12, minute: 0, on_pick: null };

  function open_calendar(iso_val, on_pick) {
    let d = new Date();
    const m = (iso_val || '').match(/^(\d{4})-(\d{2})-(\d{2})T(\d{2}):(\d{2})/);
    if (m) {
      cal_state.year = +m[1]; cal_state.month = +m[2] - 1; cal_state.day = +m[3];
      cal_state.hour = +m[4]; cal_state.minute = +m[5];
    } else {
      cal_state.year = d.getFullYear(); cal_state.month = d.getMonth(); cal_state.day = d.getDate();
      cal_state.hour = d.getHours(); cal_state.minute = d.getMinutes();
    }
    cal_state.on_pick = on_pick;
    render_calendar();
    document.getElementById('cal-bg').classList.add('open');
  }

  function close_calendar() { document.getElementById('cal-bg').classList.remove('open'); }

  function cal_shift_month(delta) {
    cal_state.month += delta;
    if (cal_state.month < 0) { cal_state.month = 11; cal_state.year--; }
    if (cal_state.month > 11) { cal_state.month = 0; cal_state.year++; }
    const max_d = new Date(cal_state.year, cal_state.month + 1, 0).getDate();
    if (cal_state.day > max_d) cal_state.day = max_d;
    render_calendar();
  }

  function cal_select_day(d) { cal_state.day = d; render_calendar(); }

  function cal_apply() {
    const p = (n) => String(n).padStart(2, '0');
    const h = +document.getElementById('cal-hr').value;
    const min = +document.getElementById('cal-min').value;
    const iso = `${cal_state.year}-${p(cal_state.month + 1)}-${p(cal_state.day)}T${p(h)}:${p(min)}`;
    if (cal_state.on_pick) cal_state.on_pick(iso);
    close_calendar();
  }

  function cal_now() { if (cal_state.on_pick) cal_state.on_pick(now_iso_minute()); close_calendar(); }
  function cal_clear() { if (cal_state.on_pick) cal_state.on_pick(''); close_calendar(); }

  function render_calendar() {
    const box = document.getElementById('cal-box');
    const today = new Date();
    const first_dow = (new Date(cal_state.year, cal_state.month, 1).getDay() + 6) % 7;
    const days_in_m = new Date(cal_state.year, cal_state.month + 1, 0).getDate();

    let cells = ['Пн','Вт','Ср','Чт','Пт','Сб','Вс'].map(w => `<div class="cal-dow">${w}</div>`).join('');
    for (let k = 0; k < first_dow; k++) cells += '<div></div>';
    for (let d = 1; d <= days_in_m; d++) {
      const is_today = (d === today.getDate() && cal_state.month === today.getMonth() && cal_state.year === today.getFullYear());
      const is_sel = (d === cal_state.day);
      cells += `<button type="button" class="cal-day${is_today?' today':''}${is_sel?' sel':''}" onclick="cal_select_day(${d})">${d}</button>`;
    }

    let hrs = '', mins = '';
    for (let h = 0; h < 24; h++) {
      const s = String(h).padStart(2, '0');
      hrs += `<option value="${h}"${h===cal_state.hour?' selected':''}>${s}</option>`;
    }
    for (let m = 0; m < 60; m++) {
      const s = String(m).padStart(2, '0');
      mins += `<option value="${m}"${m===cal_state.minute?' selected':''}>${s}</option>`;
    }

    box.innerHTML = `
      <div class="cal-top">
        <button type="button" onclick="cal_shift_month(-1)">‹</button>
        <span>${MONTHS_RU[cal_state.month]} ${cal_state.year}</span>
        <button type="button" onclick="cal_shift_month(1)">›</button>
      </div>
      <div class="cal-grid">${cells}</div>
      <div class="cal-time">
        <span>Время:</span>
        <select id="cal-hr" onchange="cal_state.hour=+this.value">${hrs}</select>
        <span>:</span>
        <select id="cal-min" onchange="cal_state.minute=+this.value">${mins}</select>
      </div>
      <div class="cal-foot">
        <button type="button" onclick="cal_clear()">Очистить</button>
        <button type="button" onclick="cal_now()">Сейчас</button>
        <button type="button" class="primary" onclick="cal_apply()">Выбрать</button>
      </div>`;
  }
)html";

    html += R"html(
  function read_modal_into_item(i) {
    const it = state.items[i];
    if (!it) return;
    it.type = document.getElementById('m-type').value;
    it.target = document.getElementById('m-target').value.trim();
    if (it.type === 'url' && it.target && !/^[a-zA-Z]+:\/\//.test(it.target)) {
      it.target = 'https://' + it.target;
    }
    it.schedule_mode = document.getElementById('m-sched').value;
    it.start_dt = document.getElementById('m-start-iso').value;
    it.end_dt = document.getElementById('m-end-iso').value;
    it.refresh_min = Math.max(0, parseInt(document.getElementById('m-refresh').value || '0', 10) || 0);
    it.x = +document.getElementById('m-x').value;
    it.y = +document.getElementById('m-y').value;
    it.w = Math.max(16, +document.getElementById('m-w').value);
    it.h = Math.max(16, +document.getElementById('m-h').value);
    it.z = parseInt(document.getElementById('m-z').value || '0', 10) || 0;
  }

  function save_modal_item(i, force_show) {
    read_modal_into_item(i);
    const it = state.items[i];
    if (it && force_show) {
      it.hidden = false;
      if (is_expired(it)) { it.schedule_mode = 'always'; it.end_dt = ''; }
    }
    close_modal();
    render_stage();
    if (lib_open) render_library();
    set_dirty(true);
    show_status('Применено (нажмите «Сохранить»)');
  }

  function pick_start_dt(i) {
    const cur = document.getElementById('m-start-iso').value;
    open_calendar(cur, (iso) => {
      document.getElementById('m-start-iso').value = iso;
      document.getElementById('m-start-disp').value = fmt_dt_ru(iso);
      if (state.items[i]) { state.items[i].start_dt = iso; update_block_geom(i); set_dirty(true); }
    });
  }

  function pick_end_dt(i) {
    const cur = document.getElementById('m-end-iso').value;
    open_calendar(cur, (iso) => {
      document.getElementById('m-end-iso').value = iso;
      document.getElementById('m-end-disp').value = fmt_dt_ru(iso);
      if (state.items[i]) { state.items[i].end_dt = iso; update_block_geom(i); set_dirty(true); }
    });
  }

  async function open_item_modal(i) {
    const it = state.items[i];
    if (!it) return;
    const box = document.getElementById('modal-box');
    box.innerHTML = `
      <div class="modal-hdr">
        <span>Настройки элемента #${i + 1}${it.hidden ? ' (в Библиотеке)' : ''}</span>
        <button onclick="close_modal()">✕</button>
      </div>
      <div class="row"><label>Тип:</label>
        <select id="m-type">
          <option value="url">Ссылка (URL)</option>
          <option value="file">HTML файл</option>
          <option value="image">Картинка / GIF</option>
        </select>
      </div>
      <div class="row"><label>${it.type==='url'?'URL:':'Файл:'}</label>
        <input type="text" id="m-target">
      </div>
      ${it.type !== 'url' ? `
      <div class="row"><label>Из библиотеки:</label>
        <select id="m-lib-pick"><option value="">— Выбрать загруженный файл —</option></select>
      </div>` : ''}
      <div class="row" style="display:${it.type==='image'?'none':'flex'}">
        <label>Обновлять (мин):</label>
        <input type="number" min="0" id="m-refresh" title="0 — выключено">
      </div>
      <div class="row"><label>Показ:</label>
        <select id="m-sched">
          <option value="always">Всегда</option>
          <option value="range">По расписанию</option>
        </select>
      </div>
      <div id="m-sched-box" style="display:${it.schedule_mode==='range'?'flex':'none'};flex-direction:column;gap:8px;">
        <div class="row"><label>Начало:</label>
          <input type="hidden" id="m-start-iso">
          <input type="text" id="m-start-disp" class="dt-inp" readonly placeholder="Не задано (нажмите)" onclick="pick_start_dt(${i})">
          <button type="button" onclick="pick_start_dt(${i})" title="Открыть календарь">📅</button>
        </div>
        <div class="row"><label>Конец:</label>
          <input type="hidden" id="m-end-iso">
          <input type="text" id="m-end-disp" class="dt-inp" readonly placeholder="Не задано (нажмите)" onclick="pick_end_dt(${i})">
          <button type="button" onclick="pick_end_dt(${i})" title="Открыть календарь">📅</button>
        </div>
      </div>
      <div class="row"><label>Позиция:</label>
        X:<input class="num" type="number" id="m-x">
        Y:<input class="num" type="number" id="m-y">
      </div>
      <div class="row"><label>Размер:</label>
        W:<input class="num" type="number" id="m-w">
        H:<input class="num" type="number" id="m-h">
      </div>
      <div class="row"><label>Слой (Z):</label>
        <input class="num" type="number" id="m-z">
        <button type="button" onclick="set_z_back(${i})">Назад</button>
        <button type="button" onclick="set_z_front(${i})">Вперёд</button>
      </div>
      <div class="modal-foot">
        ${it.hidden
          ? `<button class="warn" onclick="save_modal_item(${i}, true)">На экран</button>`
          : `<button class="warn" onclick="hide_item(${i})">Скрыть</button>`}
        <button class="primary" onclick="save_modal_item(${i}, false)">Применить</button>
      </div>`;
)html";

    html += R"html(
    document.getElementById('m-type').value = it.type;
    document.getElementById('m-target').value = it.target;
    document.getElementById('m-refresh').value = it.refresh_min || 0;
    document.getElementById('m-sched').value = it.schedule_mode || 'always';
    document.getElementById('m-start-iso').value = it.start_dt || '';
    document.getElementById('m-start-disp').value = fmt_dt_ru(it.start_dt || '');
    document.getElementById('m-end-iso').value = it.end_dt || '';
    document.getElementById('m-end-disp').value = fmt_dt_ru(it.end_dt || '');
    document.getElementById('m-x').value = it.x;
    document.getElementById('m-y').value = it.y;
    document.getElementById('m-w').value = it.w;
    document.getElementById('m-h').value = it.h;
    document.getElementById('m-z').value = it.z || 0;

    document.getElementById('modal-bg').classList.add('open');

    document.getElementById('m-type').onchange = (e) => {
      it.type = e.target.value; render_stage(); set_dirty(true); open_item_modal(i);
    };
    document.getElementById('m-target').oninput = (e) => { it.target = e.target.value; set_dirty(true); };
    document.getElementById('m-refresh').oninput = (e) => { it.refresh_min = Math.max(0, +e.target.value || 0); set_dirty(true); };
    document.getElementById('m-sched').onchange = (e) => {
      it.schedule_mode = e.target.value;
      document.getElementById('m-sched-box').style.display = it.schedule_mode === 'range' ? 'flex' : 'none';
      update_block_geom(i); set_dirty(true);
    };

    const pick = document.getElementById('m-lib-pick');
    if (pick) {
      const files = await fetch_server_files();
      files.filter(f => (it.type === 'image' ? f.kind === 'image' : f.kind === 'file')).forEach(f => {
        const opt = document.createElement('option');
        opt.value = f.path;
        const dims = (f.kind === 'image' && f.w > 0 && f.h > 0) ? `, ${f.w}×${f.h}` : '';
        opt.textContent = `${f.name} (${fmt_size(f.size)}${dims})`;
        if (it.target === f.path) opt.selected = true;
        pick.appendChild(opt);
      });
      pick.onchange = async (e) => {
        if (!e.target.value) return;
        it.target = e.target.value;
        document.getElementById('m-target').value = e.target.value;
        if (it.type === 'image') {
          const f = files.find(x => x.path === e.target.value);
          const d = await get_image_dims(e.target.value, f ? f.w : 0, f ? f.h : 0);
          it.w = d.w; it.h = d.h;
          document.getElementById('m-w').value = it.w;
          document.getElementById('m-h').value = it.h;
        }
        render_stage(); set_dirty(true);
      };
    }

    document.getElementById('m-x').oninput = (e) => { it.x = +e.target.value; update_block_geom(i); set_dirty(true); };
    document.getElementById('m-y').oninput = (e) => { it.y = +e.target.value; update_block_geom(i); set_dirty(true); };
    document.getElementById('m-w').oninput = (e) => { it.w = Math.max(16, +e.target.value); update_block_geom(i); set_dirty(true); };
    document.getElementById('m-h').oninput = (e) => { it.h = Math.max(16, +e.target.value); update_block_geom(i); set_dirty(true); };
    document.getElementById('m-z').oninput = (e) => {
      it.z = parseInt(e.target.value || '0', 10) || 0; update_block_geom(i); set_dirty(true);
    };
  }
)html";

    html += R"html(
  function open_screen_modal() {
    const box = document.getElementById('modal-box');
    box.innerHTML = `
      <div class="modal-hdr">
        <span>Настройки экрана и фона</span>
        <button onclick="close_modal()">✕</button>
      </div>
      <div class="row"><label>Фон:</label><input type="text" id="m-bg"></div>
      <div class="row"><label>Загрузить:</label><input type="file" id="m-up-bg" accept="image/*"></div>
      <div class="row"><label>Сетка:</label>
        W:<input class="num" type="number" id="m-sw">
        H:<input class="num" type="number" id="m-sh">
      </div>
      <div class="modal-foot">
        <span></span>
        <button class="primary" onclick="close_modal();render_stage();set_dirty(true);show_status('Применено (нажмите «Сохранить»)');">Применить</button>
      </div>`;
    document.getElementById('m-bg').value = state.background;
    document.getElementById('m-sw').value = state.width;
    document.getElementById('m-sh').value = state.height;
    document.getElementById('modal-bg').classList.add('open');

    document.getElementById('m-bg').oninput = (e) => {
      state.background = e.target.value;
      document.getElementById('stage').style.backgroundImage = `url('${media_url(state.background)}')`;
      set_dirty(true);
    };
    document.getElementById('m-up-bg').onchange = async (e) => {
      if (!e.target.files[0]) return;
      show_status('Загрузка...');
      const p = await upload_single_file(e.target.files[0]);
      if (p) {
        state.background = p;
        document.getElementById('m-bg').value = p;
        document.getElementById('stage').style.backgroundImage = `url('${media_url(p)}')`;
        set_dirty(true);
        show_status('Фон загружен (нажмите «Сохранить»)');
      }
    };
    document.getElementById('m-sw').onchange = (e) => { state.width = Math.max(640, +e.target.value); render_stage(); set_dirty(true); };
    document.getElementById('m-sh').onchange = (e) => { state.height = Math.max(480, +e.target.value); render_stage(); set_dirty(true); };
  }

  async function apply_state() {
    state.items.forEach((it, i) => {
      if (it.hidden || it.type !== 'file') return;
      const ifr = document.querySelector('#blk-' + i + ' iframe');
      if (!ifr) return;
      try {
        const href = ifr.contentWindow.location.href;
        if (href && href !== 'about:blank' && href.includes('/media/')) {
          it.target = decodeURIComponent(href.split('/media/')[1]);
        }
      } catch (e) {}
    });

    const lines = [
      'width=' + state.width,
      'height=' + state.height,
      'background=' + encodeURIComponent(state.background)
    ];
    state.items.forEach(it => {
      lines.push('item=' + [
        it.type, it.x, it.y, it.w, it.h,
        encodeURIComponent(it.target),
        it.schedule_mode || 'always',
        encodeURIComponent(it.start_dt || ''),
        encodeURIComponent(it.end_dt || ''),
        it.refresh_min || 0,
        it.z || 0,
        it.hidden ? 1 : 0
      ].join('|'));
    });
    const r = await fetch('/api/apply', { method: 'POST', body: lines.join('\n') });
    if (r.status === 401) { is_authed = false; sync_auth_ui(); open_login_modal(); return; }
    if (r.ok) {
      set_dirty(false);
      show_status('Сохранено!');
      render_stage();
      if (lib_open) render_library();
    } else {
      show_status('Ошибка сохранения');
    }
  }

  async function reboot_pc() {
    if (!confirm('Точно перезагрузить компьютер, на котором запущена панель?')) return;
    const r = await fetch('/api/reboot', { method: 'POST' });
    if (r.status === 401) { is_authed = false; sync_auth_ui(); open_login_modal(); return; }
    show_status('Команда перезагрузки отправлена...');
  }

  window.onresize = () => render_stage();
  setInterval(() => {
    let expired_any = false;
    state.items.forEach((it, i) => {
      if (!it.hidden && is_expired(it)) { it.hidden = true; expired_any = true; }
      else if (!it.hidden) { update_block_geom(i); }
    });
    if (expired_any) {
      render_stage();
      if (lib_open) render_library();
      show_status('Скрыто по таймеру');
    }
    if (!document.body.classList.contains('dragging') && (++prev_tick % 2 === 0)) {
      document.querySelectorAll('img.live-prev').forEach(img => {
        const url = '/api/preview?idx=' + img.dataset.idx + '&t=' + Date.now();
        const tmp = new Image();
        tmp.onload = () => {
          img.src = url;
          img.style.opacity = '1';
          const ph = img.previousElementSibling;
          if (ph && ph.classList.contains('prev-ph')) ph.style.display = 'none';
        };
        tmp.src = url;
      });
    }
  }, 1000);

  check_auth();
  load_state();
</script>
</body>
</html>
)html";

    return html;
}

void
http_server_loop(int port, std::string base_dir)
{
#ifdef _WIN32
    WSADATA wsa;
    WSAStartup(MAKEWORD(2, 2), &wsa);
#endif

    sock_t srv = socket(AF_INET, SOCK_STREAM, 0);
    if (srv == INVALID_SOCK) {
        append_log(base_dir, "HTTP error: socket() failed");
        return;
    }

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
        append_log(base_dir, "HTTP error: bind() failed on port " + std::to_string(port));
        CLOSE_SOCK(srv);
        return;
    }
    listen(srv, 16);
    g_srv_sock.store(srv);
    append_log(base_dir, "HTTP listening on port " + std::to_string(port));

    while (server_running) {
        sock_t cli = accept(srv, nullptr, nullptr);
        if (cli == INVALID_SOCK) continue;

        std::string req;
        char buf[8192];
        size_t hdr_end = std::string::npos;

        while (hdr_end == std::string::npos) {
            int n = recv(cli, buf, sizeof(buf), 0);
            if (n <= 0) break;
            req.append(buf, n);
            hdr_end = req.find("\r\n\r\n");
            if (req.size() > 65536) break;
        }

        std::string hdrs;
        if (hdr_end != std::string::npos) {
            hdrs = req.substr(0, hdr_end);
            std::string low_hdrs = hdrs;
            std::transform(low_hdrs.begin(), low_hdrs.end(), low_hdrs.begin(),
                           [](unsigned char c) { return static_cast<char>(std::tolower(c)); });

            size_t cl_pos = low_hdrs.find("content-length:");
            if (cl_pos != std::string::npos) {
                size_t content_len = static_cast<size_t>(std::strtoull(hdrs.c_str() + cl_pos + 15, nullptr, 10));
                while (req.size() - (hdr_end + 4) < content_len) {
                    int m = recv(cli, buf, sizeof(buf), 0);
                    if (m <= 0) break;
                    req.append(buf, m);
                }
            }
        }

        std::string status = "200 OK";
        std::string ctype = "text/html; charset=utf-8";
        std::string extra_headers;
        std::string body;

        if (req.rfind("GET /api/auth", 0) == 0) {
            ctype = "application/json; charset=utf-8";
            body = is_request_authed(hdrs) ? "{\"authenticated\":true}" : "{\"authenticated\":false}";
        } else if (req.rfind("POST /api/login", 0) == 0 && hdr_end != std::string::npos) {
            std::string payload = req.substr(hdr_end + 4);
            std::stringstream ss(payload);
            std::string line, u, p;
            while (std::getline(ss, line)) {
                while (!line.empty() && (line.back() == '\r' || line.back() == '\n')) line.pop_back();
                if (line.rfind("user=", 0) == 0) u = url_decode(line.substr(5));
                else if (line.rfind("pass=", 0) == 0) p = url_decode(line.substr(5));
            }
            bool ok = false;
            {
                std::lock_guard<std::mutex> lock(state_mtx);
                if (global_cfg.auth_pass.empty() || (u == global_cfg.auth_user && p == global_cfg.auth_pass)) {
                    ok = true;
                }
            }
            ctype = "application/json; charset=utf-8";
            if (ok) {
                std::string tok = generate_session_token();
                {
                    std::lock_guard<std::mutex> lock(auth_mtx);
                    active_sessions.insert(tok);
                }
                extra_headers = "Set-Cookie: sid=" + tok + "; Path=/; HttpOnly; SameSite=Lax\r\n";
                body = "{\"ok\":true}";
            } else {
                status = "401 Unauthorized";
                body = "{\"ok\":false}";
            }
        } else if (req.rfind("POST /api/logout", 0) == 0) {
            std::string sid = extract_session_cookie(hdrs);
            if (!sid.empty()) {
                std::lock_guard<std::mutex> lock(auth_mtx);
                active_sessions.erase(sid);
            }
            extra_headers = "Set-Cookie: sid=; Path=/; Max-Age=0; HttpOnly; SameSite=Lax\r\n";
            ctype = "application/json; charset=utf-8";
            body = "{\"ok\":true}";
        } else if (req.rfind("GET /api/preview", 0) == 0) {
            size_t line_end = req.find("\r\n");
            std::string fl = req.substr(0, line_end);
            int idx = -1;
            size_t ipos = fl.find("idx=");
            if (ipos != std::string::npos) idx = std::atoi(fl.c_str() + ipos + 4);
            preview_frame pf;
            bool found = false;
            {
                std::lock_guard<std::mutex> lock(preview_mtx);
                if (idx >= 0 && static_cast<size_t>(idx) < g_previews.size() && !g_previews[idx].bgra.empty()) {
                    pf = g_previews[idx];
                    found = true;
                }
            }
            if (found) {
                body = encode_bgra_to_bmp(pf);
                ctype = "image/bmp";
                extra_headers = "Cache-Control: no-store\r\n";
            } else {
                status = "404 Not Found";
                body = "No preview";
            }
        } else if (req.rfind("GET /api/state", 0) == 0) {
            ctype = "application/json; charset=utf-8";
            std::lock_guard<std::mutex> lock(state_mtx);
            sweep_expired_locked(base_dir);
            body = serialize_state_json(global_cfg);
        } else if (req.rfind("GET /api/files", 0) == 0) {
            ctype = "application/json; charset=utf-8";
            if (!is_request_authed(hdrs)) {
                status = "401 Unauthorized";
                body = "{\"error\":\"unauthorized\"}";
            } else {
                body = serialize_files_json(base_dir);
            }
        } else if (req.rfind("POST /api/delete_file", 0) == 0 && hdr_end != std::string::npos) {
            ctype = "application/json; charset=utf-8";
            if (!is_request_authed(hdrs)) {
                status = "401 Unauthorized";
                body = "{\"error\":\"unauthorized\"}";
            } else {
                std::string payload = req.substr(hdr_end + 4);
                std::string rel;
                if (payload.rfind("path=", 0) == 0) {
                    rel = url_decode(payload.substr(5));
                    while (!rel.empty() && (rel.back() == '\r' || rel.back() == '\n')) rel.pop_back();
                }
                for (char& c : rel) if (c == '\\') c = '/';
                bool deleted = false;
                if (rel.rfind("uploads/", 0) == 0 && rel.find("..") == std::string::npos) {
                    std::error_code ec;
                    deleted = fs::remove(resolve_path(base_dir, rel), ec);
                }
                body = std::string("{\"ok\":true,\"deleted\":") + (deleted ? "true}" : "false}");
            }
        } else if (req.rfind("POST /api/upload", 0) == 0 && hdr_end != std::string::npos) {
            if (!is_request_authed(hdrs)) {
                status = "401 Unauthorized";
                ctype = "application/json; charset=utf-8";
                body = "{\"error\":\"unauthorized\"}";
            } else {
                size_t line_end = req.find("\r\n");
                std::string first_line = req.substr(0, line_end);
                std::string fname = "upload.bin";
                size_t npos = first_line.find("name=");
                if (npos != std::string::npos) {
                    size_t endp = first_line.find_first_of(" &", npos + 5);
                    fname = sanitize_filename(base_dir, url_decode(first_line.substr(npos + 5, endp - (npos + 5))));
                }

                std::error_code ec;
                fs::create_directories(base_dir + "uploads", ec);
                std::string rel_path = "uploads/" + fname;
                std::ofstream out(base_dir + rel_path, std::ios::binary);
                out.write(req.data() + hdr_end + 4, static_cast<std::streamsize>(req.size() - (hdr_end + 4)));
                out.close();

                ctype = "application/json; charset=utf-8";
                body = "{\"path\":\"" + escape_json(rel_path) + "\"}";
            }
        } else if (req.rfind("GET /media/", 0) == 0) {
            size_t sp = req.find(' ', 11);
            std::string rel = url_decode(req.substr(11, sp - 11));
            if (rel.find("..") != std::string::npos) {
                status = "403 Forbidden";
                body = "Forbidden";
            } else {
                std::ifstream in(resolve_path(base_dir, rel), std::ios::binary);
                if (in.is_open()) {
                    std::ostringstream ss;
                    ss << in.rdbuf();
                    body = ss.str();
                    ctype = guess_mime(rel);
                } else {
                    status = "404 Not Found";
                    body = "Not Found";
                }
            }
        } else if (req.rfind("POST /api/apply", 0) == 0 && hdr_end != std::string::npos) {
            if (!is_request_authed(hdrs)) {
                status = "401 Unauthorized";
                ctype = "application/json; charset=utf-8";
                body = "{\"error\":\"unauthorized\"}";
            } else {
                std::string payload = req.substr(hdr_end + 4);
                std::stringstream ss(payload);
                std::string line;

                app_settings next_cfg;
                {
                    std::lock_guard<std::mutex> lock(state_mtx);
                    next_cfg.port = global_cfg.port;
                    next_cfg.width = global_cfg.width;
                    next_cfg.height = global_cfg.height;
                    next_cfg.background = global_cfg.background;
                    next_cfg.auth_user = global_cfg.auth_user;
                    next_cfg.auth_pass = global_cfg.auth_pass;
                    next_cfg.software_render = global_cfg.software_render;
                }

                while (std::getline(ss, line)) {
                    while (!line.empty() && (line.back() == '\r' || line.back() == '\n')) line.pop_back();
                    size_t eq = line.find('=');
                    if (eq == std::string::npos) continue;
                    std::string k = line.substr(0, eq);
                    std::string v = line.substr(eq + 1);

                    if (k == "width") next_cfg.width = std::max(640, std::atoi(v.c_str()));
                    else if (k == "height") next_cfg.height = std::max(480, std::atoi(v.c_str()));
                    else if (k == "background") next_cfg.background = url_decode(v);
                    else if (k == "item") {
                        std::vector<std::string> pts;
                        size_t start = 0;
                        while (true) {
                            size_t pos = v.find('|', start);
                            if (pos == std::string::npos) {
                                pts.push_back(v.substr(start));
                                break;
                            }
                            pts.push_back(v.substr(start, pos - start));
                            start = pos + 1;
                        }
                        if (pts.size() >= 6) {
                            item_spec it;
                            it.type = pts[0];
                            it.x = std::atoi(pts[1].c_str());
                            it.y = std::atoi(pts[2].c_str());
                            it.w = std::max(16, std::atoi(pts[3].c_str()));
                            it.h = std::max(16, std::atoi(pts[4].c_str()));
                            it.target = url_decode(pts[5]);
                            if (pts.size() >= 7 && !pts[6].empty()) it.schedule_mode = pts[6];
                            if (pts.size() >= 8) it.start_dt = url_decode(pts[7]);
                            if (pts.size() >= 9) it.end_dt = url_decode(pts[8]);
                            if (pts.size() >= 10) it.refresh_min = std::max(0, std::atoi(pts[9].c_str()));
                            if (pts.size() >= 11) it.z = std::atoi(pts[10].c_str());
                            if (pts.size() >= 12) it.hidden = (std::atoi(pts[11].c_str()) != 0);
                            next_cfg.items.push_back(it);
                        }
                    }
                }

                {
                    std::lock_guard<std::mutex> lock(state_mtx);
                    global_cfg = next_cfg;
                    save_config(base_dir, global_cfg);
                    reload_requested = true;
                }

                ctype = "application/json";
                body = "{\"ok\":true}";
            }
        } else if (req.rfind("POST /api/reboot", 0) == 0) {
            if (!is_request_authed(hdrs)) {
                status = "401 Unauthorized";
                ctype = "application/json; charset=utf-8";
                body = "{\"error\":\"unauthorized\"}";
            } else {
                ctype = "application/json";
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
        resp << "HTTP/1.1 " << status << "\r\n"
             << "Content-Type: " << ctype << "\r\n"
             << extra_headers
             << "Content-Length: " << body.size() << "\r\n"
             << "Connection: close\r\n\r\n";

        std::string hdr_out = resp.str();
        send(cli, hdr_out.c_str(), static_cast<int>(hdr_out.size()), 0);
        if (!body.empty()) {
            send(cli, body.data(), static_cast<int>(body.size()), 0);
        }
        CLOSE_SOCK(cli);
    }

    sock_t old_srv = g_srv_sock.exchange(INVALID_SOCK);
    if (old_srv != INVALID_SOCK) CLOSE_SOCK(old_srv);
}

void
rgba_to_bgra(unsigned char* data, size_t pixel_count)
{
    for (size_t i = 0; i < pixel_count; ++i) {
        std::swap(data[i * 4 + 0], data[i * 4 + 2]);
    }
}

SDL_Texture*
create_bgra_texture(SDL_Renderer* renderer, const unsigned char* bgra, int w, int h, bool streaming)
{
    if (!renderer || w <= 0 || h <= 0) return nullptr;
    SDL_Texture* tex = SDL_CreateTexture(
        renderer,
        SDL_PIXELFORMAT_ARGB8888,
        streaming ? SDL_TEXTUREACCESS_STREAMING : SDL_TEXTUREACCESS_STATIC,
        w, h
    );
    if (!tex) return nullptr;
    SDL_SetTextureBlendMode(tex, SDL_BLENDMODE_BLEND);
    if (bgra) {
        SDL_UpdateTexture(tex, nullptr, bgra, w * 4);
    }
    return tex;
}

SDL_Texture*
load_image_texture(SDL_Renderer* renderer, const std::string& full_path)
{
    int w = 0, h = 0, ch = 0;
    unsigned char* data = stbi_load(full_path.c_str(), &w, &h, &ch, 4);
    if (!data || w <= 0 || h <= 0) {
        if (data) stbi_image_free(data);
        return nullptr;
    }

    rgba_to_bgra(data, static_cast<size_t>(w) * static_cast<size_t>(h));

    SDL_RendererInfo rinfo{};
    int max_w = 0, max_h = 0;
    if (SDL_GetRendererInfo(renderer, &rinfo) == 0) {
        max_w = rinfo.max_texture_width;
        max_h = rinfo.max_texture_height;
    }

    SDL_Texture* tex = nullptr;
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
                            &data[(static_cast<size_t>(sy) * w + sx) * 4], 4);
            }
        }
        tex = create_bgra_texture(renderer, scaled.data(), nw, nh, false);
    } else {
        tex = create_bgra_texture(renderer, data, w, h, false);
    }

    stbi_image_free(data);
    return tex;
}

SDL_Texture*
load_background(SDL_Renderer* renderer, const std::string& dir, const std::string& preferred, std::string& loaded_name)
{
    std::vector<std::string> names = {
        preferred, "background.png", "background.jpg", "background.jpeg", "background.bmp"
    };

    for (const auto& name : names) {
        if (name.empty()) continue;
        SDL_Texture* tex = load_image_texture(renderer, resolve_path(dir, name));
        if (tex) {
            loaded_name = name;
            return tex;
        }
    }

    loaded_name = "(fallback solid)";
    int w = 64, h = 64;
    std::vector<unsigned char> buf(w * h * 4);
    for (int i = 0; i < w * h; ++i) {
        buf[i * 4 + 0] = 48;
        buf[i * 4 + 1] = 40;
        buf[i * 4 + 2] = 36;
        buf[i * 4 + 3] = 255;
    }
    return create_bgra_texture(renderer, buf.data(), w, h, false);
}

void
draw_quad_tex(SDL_Renderer* renderer, SDL_Texture* tex, int x, int y, int w, int h)
{
    if (!renderer || !tex) return;
    SDL_Rect dst{x, y, w, h};
    SDL_RenderCopy(renderer, tex, nullptr, &dst);
}

class app_config : public CefApp {
public:
    void OnBeforeCommandLineProcessing(
        const CefString& process_type,
        CefRefPtr<CefCommandLine> cmd) override
    {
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
    int m_x = 0, m_y = 0;
    int m_w = 400, m_h = 300;
    bool m_visible = true;
    std::chrono::steady_clock::time_point m_last_refresh;
    std::chrono::steady_clock::time_point m_last_preview{};

    SDL_Texture* m_tex = nullptr;
    int m_alloc_w = 0, m_alloc_h = 0;
    int m_tex_w = 400, m_tex_h = 300;

    std::vector<SDL_Texture*> m_gif_frames;
    std::vector<int> m_gif_delays;
    size_t m_gif_idx = 0;
    std::chrono::steady_clock::time_point m_gif_last;

    std::mutex m_mtx;
    std::vector<uint8_t> m_buf;
    bool m_updated = false;
    bool m_retry_pending = false;
    bool m_http_fallback_tried = false;
    int m_https_upgrades = 0;
    std::string m_retry_url;
    std::chrono::steady_clock::time_point m_next_retry{};

    CefRefPtr<CefBrowser> m_browser;

    panel_item(SDL_Renderer* renderer, const item_spec& spec, int item_idx, int px, int py, int pw, int ph, const std::string& img_path = "")
        : m_spec(spec), m_item_idx(item_idx), m_x(px), m_y(py), m_w(pw), m_h(ph),
          m_last_refresh(std::chrono::steady_clock::now()), m_tex_w(pw), m_tex_h(ph)
    {
        if (m_spec.type == "image") {
            if (ends_with_icase(img_path, ".gif")) {
                std::ifstream in(img_path, std::ios::binary);
                if (in.is_open()) {
                    std::vector<unsigned char> raw((std::istreambuf_iterator<char>(in)), {});
                    int* delays = nullptr;
                    int w = 0, h = 0, frames = 0, comp = 0;
                    unsigned char* data = stbi_load_gif_from_memory(
                        raw.data(), static_cast<int>(raw.size()), &delays, &w, &h, &frames, &comp, 4);
                    if (data && frames > 0 && w > 0 && h > 0) {
                        size_t stride = static_cast<size_t>(w) * static_cast<size_t>(h) * 4;
                        for (int f = 0; f < frames; ++f) {
                            unsigned char* frame_ptr = data + f * stride;
                            rgba_to_bgra(frame_ptr, static_cast<size_t>(w) * static_cast<size_t>(h));
                            SDL_Texture* t = create_bgra_texture(renderer, frame_ptr, w, h, false);
                            if (t) {
                                m_gif_frames.push_back(t);
                                int d = (delays && delays[f] > 0) ? delays[f] : 100;
                                m_gif_delays.push_back(d);
                            }
                        }
                        if (!m_gif_frames.empty()) {
                            m_tex = m_gif_frames[0];
                            m_gif_last = std::chrono::steady_clock::now();
                        }
                        stbi_image_free(data);
                        if (delays) stbi_image_free(delays);
                    }
                }
            }
            if (!m_tex) {
                m_tex = load_image_texture(renderer, img_path);
            }
        } else {
            m_buf.resize(static_cast<size_t>(m_w) * static_cast<size_t>(m_h) * 4, 240);
            m_tex = create_bgra_texture(renderer, m_buf.data(), m_w, m_h, true);
            m_alloc_w = m_w;
            m_alloc_h = m_h;
        }
    }

    ~panel_item()
    {
        if (!m_gif_frames.empty()) {
            for (SDL_Texture* t : m_gif_frames) {
                if (t) SDL_DestroyTexture(t);
            }
            m_gif_frames.clear();
            m_tex = nullptr;
        } else if (m_tex) {
            SDL_DestroyTexture(m_tex);
            m_tex = nullptr;
        }
    }

    bool hit(int px, int py) const
    {
        if (!m_visible) return false;
        return px >= m_x && px < (m_x + m_w) && py >= m_y && py < (m_y + m_h);
    }

    bool take_due_retry(std::chrono::steady_clock::time_point now, std::string& out_url)
    {
        std::lock_guard<std::mutex> lock(m_mtx);
        if (!m_retry_pending || m_retry_url.empty() || now < m_next_retry) return false;
        m_retry_pending = false;
        out_url = m_retry_url;
        return true;
    }

    void update_tex(SDL_Renderer* renderer)
    {
        if (m_spec.type == "image") {
            if (m_gif_frames.size() > 1) {
                auto now = std::chrono::steady_clock::now();
                auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(now - m_gif_last).count();
                if (ms >= m_gif_delays[m_gif_idx]) {
                    m_gif_idx = (m_gif_idx + 1) % m_gif_frames.size();
                    m_tex = m_gif_frames[m_gif_idx];
                    m_gif_last = now;
                }
            }
            return;
        }
        std::lock_guard<std::mutex> lock(m_mtx);
        if (!m_updated || m_buf.empty() || m_tex_w <= 0 || m_tex_h <= 0) return;
        if (!m_tex || m_alloc_w != m_tex_w || m_alloc_h != m_tex_h) {
            if (m_tex) SDL_DestroyTexture(m_tex);
            m_tex = create_bgra_texture(renderer, nullptr, m_tex_w, m_tex_h, true);
            m_alloc_w = m_tex_w;
            m_alloc_h = m_tex_h;
        }
        if (m_tex) {
            SDL_UpdateTexture(m_tex, nullptr, m_buf.data(), m_tex_w * 4);
        }
        m_updated = false;
    }

    CefRefPtr<CefRenderHandler> GetRenderHandler() override { return this; }
    CefRefPtr<CefLifeSpanHandler> GetLifeSpanHandler() override { return this; }
    CefRefPtr<CefLoadHandler> GetLoadHandler() override { return this; }
    CefRefPtr<CefDisplayHandler> GetDisplayHandler() override { return this; }
    CefRefPtr<CefRequestHandler> GetRequestHandler() override { return this; }

    bool OnBeforeBrowse(CefRefPtr<CefBrowser> browser,
                        CefRefPtr<CefFrame> frame,
                        CefRefPtr<CefRequest> request,
                        bool user_gesture,
                        bool is_redirect) override
    {
        if (frame && frame->IsMain() && request) {
            std::string url = request->GetURL().ToString();
            bool allow_http = false;
            int upgrades = 0;
            {
                std::lock_guard<std::mutex> lock(m_mtx);
                allow_http = m_http_fallback_tried;
                upgrades = m_https_upgrades;
            }
            if (!allow_http && upgrades < 5 && starts_with_icase(url, "http://")) {
                {
                    std::lock_guard<std::mutex> lock(m_mtx);
                    ++m_https_upgrades;
                }
                std::string https_url = "https://" + url.substr(7);
                append_log(g_base_dir, std::string("CEF HTTP->HTTPS ") +
                           (is_redirect ? "(redirect) " : "") + url + " -> " + https_url);
                frame->LoadURL(https_url);
                return true;
            }
        }
        return false;
    }

    void OnFullscreenModeChange(CefRefPtr<CefBrowser> browser, bool fullscreen) override
    {
        if (browser) {
            browser->GetHost()->WasResized();
            browser->GetHost()->Invalidate(PET_VIEW);
        }
    }

    bool OnBeforePopup(
        CefRefPtr<CefBrowser> browser,
        CefRefPtr<CefFrame> frame,
#if CEF_VERSION_MAJOR >= 131
        int popup_id,
#endif
        const CefString& target_url,
        const CefString& target_frame_name,
        CefLifeSpanHandler::WindowOpenDisposition target_disposition,
        bool user_gesture,
        const CefPopupFeatures& popupFeatures,
        CefWindowInfo& windowInfo,
        CefRefPtr<CefClient>& client,
        CefBrowserSettings& settings,
        CefRefPtr<CefDictionaryValue>& extra_info,
        bool* no_javascript_access) override
    {
        if (browser && browser->GetMainFrame() && !target_url.empty()) {
            browser->GetMainFrame()->LoadURL(target_url);
        }
        return true;
    }

    void OnAfterCreated(CefRefPtr<CefBrowser> b) override
    {
        m_browser = b;
        b->GetHost()->WasResized();
        b->GetHost()->Invalidate(PET_VIEW);
    }

    void OnLoadEnd(CefRefPtr<CefBrowser> b, CefRefPtr<CefFrame> frame, int status) override
    {
        if (frame && frame->IsMain()) {
            std::string cur = frame->GetURL().ToString();
            if (cur.rfind("data:", 0) != 0) {
                std::lock_guard<std::mutex> lock(m_mtx);
                m_retry_pending = false;
            }
            b->GetHost()->WasResized();
            b->GetHost()->Invalidate(PET_VIEW);
        }
    }

    void OnLoadError(CefRefPtr<CefBrowser> b, CefRefPtr<CefFrame> frame,
                     ErrorCode errorCode, const CefString& errorText,
                     const CefString& failedUrl) override
    {
        if (errorCode == ERR_ABORTED || !frame || !frame->IsMain()) return;
        std::string url = failedUrl.ToString();
        if (url.rfind("data:", 0) == 0) return;
        int ec = static_cast<int>(errorCode);
        if (starts_with_icase(url, "https://") && starts_with_icase(trim_str(m_spec.target), "http://") &&
            !m_http_fallback_tried && (ec == -107 || ec == -113 || ec == -100 || ec == -324)) {
            m_http_fallback_tried = true;
            std::string fb = "http://" + url.substr(8);
            append_log(g_base_dir, "CEF HTTPS->HTTP fallback URL=" + fb);
            frame->LoadURL(fb);
            return;
        }
        std::string err = errorText.ToString();
        {
            std::lock_guard<std::mutex> lock(m_mtx);
            m_retry_url = url;
            m_retry_pending = true;
            m_next_retry = std::chrono::steady_clock::now() + std::chrono::seconds(30);
        }
        append_log(g_base_dir, "CEF LoadError [" + std::to_string(static_cast<int>(errorCode)) +
                   " " + err + "] URL=" + url + " (retry in 30s)");
        std::ostringstream page;
        page << "<!DOCTYPE html><html><meta charset='utf-8'><body style='background:#1e2228;color:#f0f0f0;"
                "font-family:Tahoma,sans-serif;padding:32px;font-size:20px;line-height:1.5;'>"
                "<h2 style='color:#ff6b6b;margin-top:0;'>Ошибка загрузки страницы</h2>"
                "<p><b>Код:</b> " << err << " (" << static_cast<int>(errorCode) << ")</p>"
                "<p style='word-break:break-all;'><b>URL:</b> " << url << "</p>"
                "<p style='color:#9aa6b8;'>Повторная попытка через 30 сек…</p>"
                "</body></html>";
        std::string raw = page.str();
        std::string enc;
        static const char* hex = "0123456789ABCDEF";
        for (unsigned char c : raw) {
            if (std::isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~') enc.push_back(static_cast<char>(c));
            else { enc.push_back('%'); enc.push_back(hex[(c >> 4) & 0xF]); enc.push_back(hex[c & 0xF]); }
        }
        frame->LoadURL("data:text/html;charset=utf-8," + enc);
    }

    bool OnConsoleMessage(CefRefPtr<CefBrowser> b, cef_log_severity_t level,
                          const CefString& message, const CefString& source, int line) override
    {
        if (level >= LOGSEVERITY_ERROR) {
            append_log(g_base_dir, "CEF JS Error: " + message.ToString() +
                       " (" + source.ToString() + ":" + std::to_string(line) + ")");
        }
        return false;
    }

    void OnBeforeClose(CefRefPtr<CefBrowser> b) override
    {
        m_browser = nullptr;
    }

    void GetViewRect(CefRefPtr<CefBrowser> b, CefRect& rect) override
    {
        std::lock_guard<std::mutex> lock(m_mtx);
        rect.Set(0, 0, m_w, m_h);
    }

    void OnPaint(CefRefPtr<CefBrowser> b, PaintElementType type,
                 const RectList& rects, const void* buffer, int pw, int ph) override
    {
        if (type != PET_VIEW || !buffer || pw <= 0 || ph <= 0) return;
        preview_frame pf;
        bool update_prev = false;
        {
            std::lock_guard<std::mutex> lock(m_mtx);
            m_tex_w = pw;
            m_tex_h = ph;
            m_buf.resize(static_cast<size_t>(pw) * static_cast<size_t>(ph) * 4);
            std::memcpy(m_buf.data(), buffer, m_buf.size());
            m_updated = true;

            if (m_item_idx >= 0) {
                auto now = std::chrono::steady_clock::now();
                if (m_last_preview.time_since_epoch().count() == 0 ||
                    std::chrono::duration_cast<std::chrono::milliseconds>(now - m_last_preview).count() >= 1000) {
                    m_last_preview = now;
                    int step = (pw > 640) ? 2 : 1;
                    int dw = std::max(1, pw / step);
                    int dh = std::max(1, ph / step);
                    pf.w = dw;
                    pf.h = dh;
                    pf.bgra.resize(static_cast<size_t>(dw) * dh * 4);
                    const uint8_t* src_px = static_cast<const uint8_t*>(buffer);
                    for (int y = 0; y < dh; ++y) {
                        int sy = std::min(ph - 1, y * step);
                        for (int x = 0; x < dw; ++x) {
                            int sx = std::min(pw - 1, x * step);
                            std::memcpy(&pf.bgra[(static_cast<size_t>(y) * dw + x) * 4],
                                        &src_px[(static_cast<size_t>(sy) * pw + sx) * 4], 4);
                        }
                    }
                    update_prev = true;
                }
            }
        }
        if (update_prev) {
            std::lock_guard<std::mutex> plock(preview_mtx);
            if (static_cast<size_t>(m_item_idx) >= g_previews.size()) {
                g_previews.resize(static_cast<size_t>(m_item_idx) + 1);
            }
            g_previews[m_item_idx] = std::move(pf);
        }
    }

    IMPLEMENT_REFCOUNTING(panel_item);
};

#ifdef _WIN32
static BOOL WINAPI win_ctrl_handler(DWORD type)
{
    if (type == CTRL_C_EVENT || type == CTRL_CLOSE_EVENT || type == CTRL_BREAK_EVENT) {
        g_quit_requested = true;
        return TRUE;
    }
    return FALSE;
}
#endif

int
main(int argc, char* argv[])
{
#ifdef _WIN32
    CefMainArgs main_args(GetModuleHandle(nullptr));
#else
    CefMainArgs main_args(argc, argv);
#endif

    CefRefPtr<app_config> app(new app_config());
    int code = CefExecuteProcess(main_args, app, nullptr);
    if (code >= 0) return code;

#ifdef _WIN32
    HANDLE single_inst = CreateMutexA(nullptr, TRUE, "Local\\MinimalCefWorkspace_SingleInstance");
    if (single_inst && GetLastError() == ERROR_ALREADY_EXISTS) {
        CloseHandle(single_inst);
        return 0;
    }
#endif

    CefSettings settings;
    settings.windowless_rendering_enabled = true;
    settings.no_sandbox = true;
    settings.log_severity = LOGSEVERITY_WARNING;
    if (!CefInitialize(main_args, settings, app, nullptr)) {
#ifdef _WIN32
        if (single_inst) CloseHandle(single_inst);
#endif
        return -1;
    }

#ifdef _WIN32
    SetConsoleCtrlHandler(win_ctrl_handler, TRUE);
#endif

    SDL_Init(SDL_INIT_VIDEO);

    char* base_ptr = SDL_GetBasePath();
    std::string base_dir = base_ptr ? base_ptr : "./";
    if (base_ptr) SDL_free(base_ptr);
    for (char& c : base_dir) if (c == '\\') c = '/';
    g_base_dir = base_dir;

    {
        std::ofstream clr(base_dir + "startup.log", std::ios::trunc);
    }
    append_log(base_dir, "Starting MinimalCefWorkspace in " + base_dir);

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
    if (SDL_GetDesktopDisplayMode(0, &dm) == 0 && dm.w > 0 && dm.h > 0) {
        init_w = dm.w;
        init_h = dm.h;
    }

    SDL_Window* window = SDL_CreateWindow(
        "Workspace",
        SDL_WINDOWPOS_UNDEFINED, SDL_WINDOWPOS_UNDEFINED,
        init_w, init_h,
        SDL_WINDOW_SHOWN | SDL_WINDOW_FULLSCREEN_DESKTOP | SDL_WINDOW_BORDERLESS | SDL_WINDOW_ALLOW_HIGHDPI
    );

    SDL_SetHint(SDL_HINT_RENDER_SCALE_QUALITY, "1");
    SDL_Renderer* renderer = nullptr;
    if (!force_sw) {
        renderer = SDL_CreateRenderer(window, -1, SDL_RENDERER_ACCELERATED | SDL_RENDERER_PRESENTVSYNC);
        if (!renderer) {
            renderer = SDL_CreateRenderer(window, -1, SDL_RENDERER_ACCELERATED);
        }
    }
    if (!renderer) {
        renderer = SDL_CreateRenderer(window, -1, SDL_RENDERER_SOFTWARE);
    }

    bool has_vsync = false;
    if (renderer) {
        SDL_RendererInfo rinfo{};
        if (SDL_GetRendererInfo(renderer, &rinfo) == 0) {
            has_vsync = (rinfo.flags & SDL_RENDERER_PRESENTVSYNC) != 0;
            append_log(base_dir, std::string("SDL Renderer: ") + (rinfo.name ? rinfo.name : "unknown") +
                       " (max tex " + std::to_string(rinfo.max_texture_width) + "x" +
                       std::to_string(rinfo.max_texture_height) + ", vsync=" + (has_vsync ? "1" : "0") + ")");
        }
    } else {
        append_log(base_dir, std::string("FATAL: SDL_CreateRenderer failed: ") + SDL_GetError());
    }

    int draw_w = init_w, draw_h = init_h;
    if (!renderer || SDL_GetRendererOutputSize(renderer, &draw_w, &draw_h) != 0 || draw_w <= 0 || draw_h <= 0) {
        SDL_GetWindowSize(window, &draw_w, &draw_h);
    }
    append_log(base_dir, "Drawable size: " + std::to_string(draw_w) + "x" + std::to_string(draw_h));

    SDL_Texture* bg_tex = nullptr;
    std::vector<CefRefPtr<panel_item>> panels;

    auto rebuild_panels = [&](const app_settings& cfg) {
        for (auto& p : panels) {
            if (p->m_browser) p->m_browser->GetHost()->CloseBrowser(true);
        }
        panels.clear();

        if (renderer) {
            SDL_GetRendererOutputSize(renderer, &draw_w, &draw_h);
        }
        if (bg_tex) {
            SDL_DestroyTexture(bg_tex);
            bg_tex = nullptr;
        }
        std::string loaded_bg;
        bg_tex = load_background(renderer, base_dir, cfg.background, loaded_bg);
        append_log(base_dir, "Background loaded: " + loaded_bg + (bg_tex ? " [OK]" : " [NULL]"));

        {
            std::lock_guard<std::mutex> plock(preview_mtx);
            g_previews.assign(cfg.items.size(), preview_frame{});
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
                CefRefPtr<panel_item> item = new panel_item(renderer, it, static_cast<int>(idx), px, py, pw, ph, resolve_path(base_dir, it.target));
                item->m_visible = is_item_active(it, now_iso);
                panels.push_back(item);
            } else {
                CefRefPtr<panel_item> item = new panel_item(renderer, it, static_cast<int>(idx), px, py, pw, ph);
                item->m_visible = is_item_active(it, now_iso);
                panels.push_back(item);

                CefWindowInfo info;
                info.SetAsWindowless(0);
                CefBrowserSettings bset;
                bset.windowless_frame_rate = 60;
                bset.background_color = CefColorSetARGB(255, 255, 255, 255);

                std::string url = format_cef_url(base_dir, it.type, it.target);
                CefBrowserHost::CreateBrowser(info, item, url, bset, nullptr, nullptr);
            }
        }

        std::stable_sort(panels.begin(), panels.end(),
            [](const CefRefPtr<panel_item>& a, const CefRefPtr<panel_item>& b) {
                return a->m_spec.z < b->m_spec.z;
            });
        append_log(base_dir, "Panels active: " + std::to_string(panels.size()));
    };

    auto reload_panel_browser = [&](CefRefPtr<panel_item>& p, bool ignore_cache) {
        if (!p->m_browser) return;
        CefRefPtr<CefFrame> mf = p->m_browser->GetMainFrame();
        if (mf && mf->GetURL().ToString().rfind("data:", 0) == 0) {
            mf->LoadURL(format_cef_url(base_dir, p->m_spec.type, p->m_spec.target));
        } else if (ignore_cache) {
            p->m_browser->ReloadIgnoreCache();
        } else {
            p->m_browser->Reload();
        }
    };

    {
        std::lock_guard<std::mutex> lock(state_mtx);
        rebuild_panels(global_cfg);
    }

    std::thread srv_thread(http_server_loop, port, base_dir);
    srv_thread.detach();

    auto map_mouse = [&](int raw_x, int raw_y, int& out_x, int& out_y) {
        int win_w = 1, win_h = 1;
        SDL_GetWindowSize(window, &win_w, &win_h);
        if (renderer) SDL_GetRendererOutputSize(renderer, &draw_w, &draw_h);
        out_x = (win_w > 0) ? (raw_x * draw_w / win_w) : raw_x;
        out_y = (win_h > 0) ? (raw_y * draw_h / win_h) : raw_y;
    };

    auto find_target_panel = [&](int mx, int my) -> CefRefPtr<panel_item> {
        for (int i = static_cast<int>(panels.size()) - 1; i >= 0; --i) {
            if (panels[i]->hit(mx, my)) return panels[i];
        }
        return nullptr;
    };

    auto last_periodic_check = std::chrono::steady_clock::now();
    bool running = true;

    while (running && !g_quit_requested) {
        auto now_tp = std::chrono::steady_clock::now();
        if (std::chrono::duration_cast<std::chrono::seconds>(now_tp - last_periodic_check).count() >= 1) {
            last_periodic_check = now_tp;
            {
                std::lock_guard<std::mutex> lock(state_mtx);
                sweep_expired_locked(base_dir);
            }
            std::string now_iso = current_local_iso_minute();
            for (auto& p : panels) {
                p->m_visible = is_item_active(p->m_spec, now_iso);
                std::string retry_url;
                if (p->m_browser && p->take_due_retry(now_tp, retry_url)) {
                    append_log(base_dir, "CEF Auto-Retry URL=" + retry_url);
                    p->m_browser->GetMainFrame()->LoadURL(retry_url);
                }
                if (p->m_browser && p->m_spec.refresh_min > 0) {
                    auto elapsed = std::chrono::duration_cast<std::chrono::seconds>(now_tp - p->m_last_refresh).count();
                    if (elapsed >= static_cast<long long>(p->m_spec.refresh_min) * 60) {
                        p->m_last_refresh = now_tp;
                        reload_panel_browser(p, true);
                    }
                }
            }
        }

        {
            bool need_reload = false;
            bool need_prune = false;
            app_settings cfg_copy;
            {
                std::lock_guard<std::mutex> lock(state_mtx);
                if (reload_requested) {
                    reload_requested = false;
                    prune_expired_requested = false;
                    need_reload = true;
                    cfg_copy = global_cfg;
                } else if (prune_expired_requested) {
                    prune_expired_requested = false;
                    need_prune = true;
                }
            }
            if (need_reload) {
                rebuild_panels(cfg_copy);
            } else if (need_prune) {
                std::string now_iso = current_local_iso_minute();
                for (auto it = panels.begin(); it != panels.end(); ) {
                    if (is_item_expired((*it)->m_spec, now_iso)) {
                        if ((*it)->m_browser) (*it)->m_browser->GetHost()->CloseBrowser(true);
                        it = panels.erase(it);
                    } else {
                        ++it;
                    }
                }
            }
        }

        SDL_Event ev;
        while (SDL_PollEvent(&ev)) {
            if (ev.type == SDL_QUIT) running = false;

            if (ev.type == SDL_KEYDOWN) {
                SDL_Keycode sym = ev.key.keysym.sym;
                SDL_Keymod mod = SDL_GetModState();
                bool ctrl = (mod & KMOD_CTRL) != 0;
                bool shift = (mod & KMOD_SHIFT) != 0;

                if (ctrl && shift && sym == SDLK_q) {
                    running = false;
                } else if (sym == SDLK_F5) {
                    for (auto& p : panels) {
                        reload_panel_browser(p, false);
                    }
                }
            }

            if (ev.type == SDL_MOUSEBUTTONDOWN && ev.button.button == SDL_BUTTON_LEFT) {
                int mx = 0, my = 0;
                map_mouse(ev.button.x, ev.button.y, mx, my);
                auto p = find_target_panel(mx, my);
                if (p && p->m_browser) {
                    CefMouseEvent cev;
                    cev.x = mx - p->m_x;
                    cev.y = my - p->m_y;
                    p->m_browser->GetHost()->SetFocus(true);
                    p->m_browser->GetHost()->SendMouseClickEvent(cev, MBT_LEFT, false, 1);
                }
            }

            if (ev.type == SDL_MOUSEBUTTONUP && ev.button.button == SDL_BUTTON_LEFT) {
                int mx = 0, my = 0;
                map_mouse(ev.button.x, ev.button.y, mx, my);
                auto p = find_target_panel(mx, my);
                if (p && p->m_browser) {
                    CefMouseEvent cev;
                    cev.x = mx - p->m_x;
                    cev.y = my - p->m_y;
                    p->m_browser->GetHost()->SendMouseClickEvent(cev, MBT_LEFT, true, 1);
                }
            }

            if (ev.type == SDL_MOUSEMOTION) {
                int mx = 0, my = 0;
                map_mouse(ev.motion.x, ev.motion.y, mx, my);
                auto p = find_target_panel(mx, my);
                if (p && p->m_browser) {
                    CefMouseEvent cev;
                    cev.x = mx - p->m_x;
                    cev.y = my - p->m_y;
                    p->m_browser->GetHost()->SendMouseMoveEvent(cev, false);
                }
            }

            if (ev.type == SDL_MOUSEWHEEL) {
                int raw_x = 0, raw_y = 0, mx = 0, my = 0;
                SDL_GetMouseState(&raw_x, &raw_y);
                map_mouse(raw_x, raw_y, mx, my);
                auto p = find_target_panel(mx, my);
                if (p && p->m_browser) {
                    CefMouseEvent cev;
                    cev.x = mx - p->m_x;
                    cev.y = my - p->m_y;
                    p->m_browser->GetHost()->SendMouseWheelEvent(cev, ev.wheel.x * 120, ev.wheel.y * 120);
                }
            }
        }

        CefDoMessageLoopWork();

        if (renderer) {
            SDL_GetRendererOutputSize(renderer, &draw_w, &draw_h);
            SDL_SetRenderDrawColor(renderer, 36, 40, 48, 255);
            SDL_RenderClear(renderer);

            draw_quad_tex(renderer, bg_tex, 0, 0, draw_w, draw_h);
            for (auto& p : panels) {
                if (!p->m_visible) continue;
                p->update_tex(renderer);
                draw_quad_tex(renderer, p->m_tex, p->m_x, p->m_y, p->m_w, p->m_h);
            }

            SDL_RenderPresent(renderer);
        }

        if (!has_vsync) {
            SDL_Delay(16);
        }
    }

    server_running = false;
    sock_t srv_to_close = g_srv_sock.exchange(INVALID_SOCK);
    if (srv_to_close != INVALID_SOCK) CLOSE_SOCK(srv_to_close);

    for (auto& p : panels) {
        if (p->m_browser) p->m_browser->GetHost()->CloseBrowser(true);
    }
    auto close_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while (std::chrono::steady_clock::now() < close_deadline) {
        bool any_open = false;
        for (auto& p : panels) {
            if (p->m_browser) { any_open = true; break; }
        }
        if (!any_open) break;
        CefDoMessageLoopWork();
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }

    if (bg_tex) {
        SDL_DestroyTexture(bg_tex);
        bg_tex = nullptr;
    }
    panels.clear();

    if (renderer) SDL_DestroyRenderer(renderer);
    if (window) SDL_DestroyWindow(window);
    SDL_Quit();
    CefShutdown();
#ifdef _WIN32
    if (single_inst) CloseHandle(single_inst);
#endif
    return 0;
}
