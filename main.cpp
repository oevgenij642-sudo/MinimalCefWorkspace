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
#include <cstring>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <cmath>
#include <chrono>

#define STB_IMAGE_IMPLEMENTATION
#include "stb_image.h"

#define SDL_MAIN_HANDLED
#include <SDL.h>
#include <SDL_opengl.h>

#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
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

#include "include/cef_app.h"
#include "include/cef_client.h"
#include "include/cef_render_handler.h"
#include "include/cef_life_span_handler.h"
#include "include/cef_load_handler.h"
#include "include/cef_display_handler.h"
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
};

struct app_settings {
    int port = 8080;
    int width = 1360;
    int height = 840;
    std::string background = "background.png";
    std::string auth_user = "admin";
    std::string auth_pass = "admin123";
    std::vector<item_spec> items;
};

std::mutex state_mtx;
app_settings global_cfg;
bool reload_requested = false;
std::atomic<bool> server_running{true};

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

bool
is_item_active(const item_spec& it, const std::string& now_iso)
{
    if (it.schedule_mode != "range") return true;
    if (!it.start_dt.empty() && now_iso < it.start_dt) return false;
    if (!it.end_dt.empty() && now_iso >= it.end_dt) return false;
    return true;
}

std::string
base64_encode(const std::string& in)
{
    static const char* tbl = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    int val = 0, valb = -6;
    for (unsigned char c : in) {
        val = (val << 8) + c;
        valb += 8;
        while (valb >= 0) {
            out.push_back(tbl[(val >> valb) & 0x3F]);
            valb -= 6;
        }
    }
    if (valb > -6) out.push_back(tbl[((val << 8) >> (valb + 8)) & 0x3F]);
    while (out.size() % 4) out.push_back('=');
    return out;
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
sanitize_filename(const std::string& raw)
{
    std::string name = raw;
    size_t slash = name.find_last_of("/\\");
    if (slash != std::string::npos) name = name.substr(slash + 1);
    std::string clean;
    for (char c : name) {
        if (std::isalnum(static_cast<unsigned char>(c)) || c == '.' || c == '_' || c == '-') {
            clean += c;
        } else {
            clean += '_';
        }
    }
    if (clean.empty() || clean == "." || clean == "..") clean = "file.bin";
    return clean;
}

std::string
guess_mime(const std::string& path)
{
    std::string low = path;
    std::transform(low.begin(), low.end(), low.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    if (low.ends_with(".png")) return "image/png";
    if (low.ends_with(".jpg") || low.ends_with(".jpeg")) return "image/jpeg";
    if (low.ends_with(".bmp")) return "image/bmp";
    if (low.ends_with(".gif")) return "image/gif";
    if (low.ends_with(".webp")) return "image/webp";
    if (low.ends_with(".svg")) return "image/svg+xml";
    if (low.ends_with(".html") || low.ends_with(".htm")) return "text/html; charset=utf-8";
    if (low.ends_with(".css")) return "text/css; charset=utf-8";
    if (low.ends_with(".js")) return "application/javascript; charset=utf-8";
    return "application/octet-stream";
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
    std::string val = raw;
    for (char& c : val) {
        if (c == '\\') c = '/';
    }

    if (type == "file") {
        if (val.rfind("file://", 0) == 0) return val;
        std::string full = resolve_path(base_dir, val);
        if (!full.empty() && full[0] == '/') return "file://" + full;
        return "file:///" + full;
    }

    if (val.rfind("http://", 0) == 0 || val.rfind("https://", 0) == 0 || val.rfind("file://", 0) == 0) {
        return val;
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
        << "auth_pass=" << cfg.auth_pass << "\n";
    for (const auto& it : cfg.items) {
        out << "item=" << it.type << "|" << it.x << "|" << it.y << "|"
            << it.w << "|" << it.h << "|" << it.target << "|"
            << (it.schedule_mode.empty() ? "always" : it.schedule_mode) << "|"
            << it.start_dt << "|" << it.end_dt << "\n";
    }
    out.flush();
}

app_settings
load_config(const std::string& base_dir)
{
    app_settings cfg;
    std::string path = base_dir + "config.ini";
    std::ifstream in(path);

    if (!in.is_open()) {
        cfg.items = {
            {"url",   20,  20, 650, 390, "https://www.google.com", "always", "", ""},
            {"file",  690, 20, 650, 390, "demo_local.html",        "always", "", ""},
            {"image", 20, 430, 650, 390, "background.png",         "always", "", ""},
            {"url",   690, 430, 650, 390, "https://www.wikipedia.org", "always", "", ""}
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
                it.w = std::max(80, std::atoi(parts[3].c_str()));
                it.h = std::max(60, std::atoi(parts[4].c_str()));
                it.target = parts[5];
                if (parts.size() >= 7 && !parts[6].empty()) it.schedule_mode = parts[6];
                if (parts.size() >= 8) it.start_dt = parts[7];
                if (parts.size() >= 9) it.end_dt = parts[8];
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
           << ",\"end_dt\":\"" << escape_json(it.end_dt) << "\"}";
        if (i + 1 < cfg.items.size()) ss << ",";
    }
    ss << "]}";
    return ss.str();
}

std::string
get_admin_html()
{
    return R"html(
<!DOCTYPE html>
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
    background-color: #242830; background-size: 100% 100%;
    background-position: center; overflow: hidden; user-select: none;
  }
  .toolbar {
    position: fixed; top: 10px; right: 12px; z-index: 100;
    display: flex; gap: 6px; align-items: center;
    background: rgba(24, 27, 32, 0.88); border: 1px solid #444b57;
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
  button.warn { background: #b87a14; border-color: #e09c2b; font-weight: bold; }
  button.danger { background: #8a2c2c; border-color: #b84242; }
  button.danger:hover { background: #a83535; }
  .edit-only { display: none; }
  .editing .edit-only { display: inline-block; }
  #status { font-size: 12px; color: #7cd992; margin-right: 4px; }

  .blk { position: absolute; overflow: hidden; }
  .editing .blk { outline: 2px solid #5aa2e0; }
  .editing .blk:hover { outline-color: #f0b429; }
  .blk.sched-off { opacity: 0.35; }
  body:not(.editing) .blk.sched-off { display: none; }
  .blk iframe, .blk img {
    width: 100%; height: 100%; border: 0; display: block; object-fit: fill;
  }
  body.dragging iframe { pointer-events: none; }
  .blk .overlay {
    display: none; position: absolute; top: 0; left: 0; right: 0; height: 24px;
    background: rgba(20, 30, 45, 0.85); border-bottom: 1px solid #5aa2e0;
    color: #fff; font-size: 11px; padding: 0 4px 0 6px; cursor: move;
    align-items: center; justify-content: space-between; gap: 6px; z-index: 5;
  }
  .editing .blk .overlay { display: flex; }
  .blk .overlay .lbl {
    overflow: hidden; text-overflow: ellipsis; white-space: nowrap;
  }
  .blk .gear-btn {
    padding: 1px 6px; font-size: 12px; line-height: 16px;
    background: #353b45; border: 1px solid #6a7382; color: #fff; cursor: pointer;
  }
  .blk .gear-btn:hover { background: #f0b429; color: #000; border-color: #f0b429; }
  .blk .rsz {
    display: none; position: absolute; right: 0; bottom: 0; width: 14px; height: 14px;
    background: #f0b429; cursor: nwse-resize; z-index: 5;
  }
  .editing .blk .rsz { display: block; }

  .modal-bg {
    display: none; position: fixed; inset: 0; z-index: 200;
    background: rgba(0, 0, 0, 0.6); align-items: center; justify-content: center;
  }
  .modal-bg.open { display: flex; }
  .modal {
    width: 400px; background: #1e2228; border: 1px solid #48505e;
    border-radius: 6px; padding: 14px 16px; display: flex; flex-direction: column; gap: 10px;
    box-shadow: 0 8px 28px rgba(0,0,0,0.7);
  }
  .modal-hdr {
    display: flex; justify-content: space-between; align-items: center;
    border-bottom: 1px solid #353b45; padding-bottom: 8px; font-weight: bold;
  }
  .row { display: flex; gap: 8px; align-items: center; }
  .row label { width: 82px; color: #bbb; font-size: 12px; flex-shrink: 0; }
  input[type="text"], input[type="number"], input[type="datetime-local"], select {
    flex: 1; padding: 5px 7px; background: #121418; color: #fff;
    border: 1px solid #4d5563; border-radius: 2px; font-family: Consolas, monospace; font-size: 12px;
    min-width: 0;
  }
  .num { width: 72px; flex: none !important; }
  .modal-foot {
    display: flex; justify-content: space-between; margin-top: 6px;
    border-top: 1px solid #353b45; padding-top: 10px;
  }
</style>
</head>
<body>
  <div class="toolbar">
    <span id="status"></span>
    <button class="edit-only" onclick="add_item('url')">+ Ссылка</button>
    <button class="edit-only" onclick="add_item('file')">+ HTML</button>
    <button class="edit-only" onclick="add_item('image')">+ Картинка</button>
    <button class="edit-only" onclick="open_screen_modal()">Фон / Экран</button>
    <button class="primary edit-only" onclick="apply_state()">Сохранить</button>
    <button id="toggle-btn" class="warn" onclick="toggle_edit()">Редактировать</button>
    <button class="danger" onclick="reboot_pc()">Перезагрузить ПК</button>
  </div>

  <div id="stage"></div>

  <div id="modal-bg" class="modal-bg" onclick="if(event.target===this) close_modal()">
    <div class="modal" id="modal-box"></div>
  </div>

<script>
  let state = { width: 1360, height: 840, background: 'background.png', items: [] };
  let edit_mode = false;

  function sx() { return window.innerWidth / state.width; }
  function sy() { return window.innerHeight / state.height; }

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

  function is_active(it) {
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

  function toggle_edit() {
    edit_mode = !edit_mode;
    document.body.classList.toggle('editing', edit_mode);
    document.getElementById('toggle-btn').textContent = edit_mode ? 'Готово' : 'Редактировать';
    if (!edit_mode) close_modal();
  }

  async function load_state() {
    const r = await fetch('/api/state');
    state = await r.json();
    render_stage();
  }

  function add_item(type) {
    const def = type === 'url' ? 'https://example.com' : (type === 'file' ? 'demo_local.html' : 'background.png');
    state.items.push({
      type, x: 60, y: 60, w: 420, h: 300, target: def,
      schedule_mode: 'always', start_dt: '', end_dt: ''
    });
    render_stage();
    open_item_modal(state.items.length - 1);
  }

  function del_item(i) {
    state.items.splice(i, 1);
    close_modal();
    render_stage();
  }

  async function upload_file(file, on_done) {
    if (!file) return;
    show_status('Загрузка...');
    const r = await fetch('/api/upload?name=' + encodeURIComponent(file.name), {
      method: 'POST', body: file
    });
    if (r.ok) {
      const data = await r.json();
      show_status('Загружено!');
      on_done(data.path);
    } else {
      show_status('Ошибка загрузки');
    }
  }

  function update_block_geom(i) {
    const el = document.getElementById('blk-' + i);
    const it = state.items[i];
    if (!el || !it) return;
    el.style.left = Math.round(it.x * sx()) + 'px';
    el.style.top = Math.round(it.y * sy()) + 'px';
    el.style.width = Math.round(it.w * sx()) + 'px';
    el.style.height = Math.round(it.h * sy()) + 'px';
    el.classList.toggle('sched-off', !is_active(it));
    const lbl = document.getElementById('lbl-' + i);
    const badge = it.schedule_mode === 'range' ? '⏱ ' : '';
    if (lbl) lbl.textContent = badge + '#' + (i + 1) + ' [' + it.type + '] ' + it.target;
  }

  function render_stage() {
    const st = document.getElementById('stage');
    st.style.backgroundImage = state.background ? `url('${media_url(state.background)}')` : 'none';
    st.innerHTML = '';

    state.items.forEach((it, i) => {
      const el = document.createElement('div');
      el.id = 'blk-' + i;
      el.className = 'blk' + (is_active(it) ? '' : ' sched-off');
      el.style.left = Math.round(it.x * sx()) + 'px';
      el.style.top = Math.round(it.y * sy()) + 'px';
      el.style.width = Math.round(it.w * sx()) + 'px';
      el.style.height = Math.round(it.h * sy()) + 'px';

      if (it.type === 'image') {
        const img = document.createElement('img');
        img.src = media_url(it.target);
        el.appendChild(img);
      } else {
        const ifr = document.createElement('iframe');
        ifr.src = (it.type === 'file') ? media_url(it.target) : it.target;
        ifr.setAttribute('allowfullscreen', '');
        ifr.setAttribute('allow', 'fullscreen; autoplay');
        el.appendChild(ifr);
      }

      const ov = document.createElement('div');
      ov.className = 'overlay';
      const badge = it.schedule_mode === 'range' ? '⏱ ' : '';
      ov.innerHTML = `<span class="lbl" id="lbl-${i}"></span><button class="gear-btn" title="Настройки">⚙</button>`;
      ov.querySelector('.lbl').textContent = badge + '#' + (i + 1) + ' [' + it.type + '] ' + it.target;

      const gear = ov.querySelector('.gear-btn');
      gear.onmousedown = (e) => e.stopPropagation();
      gear.onclick = (e) => {
        e.stopPropagation();
        open_item_modal(i);
      };

      const start_drag = (e, is_rsz) => {
        if (!edit_mode) return;
        e.stopPropagation();
        document.body.classList.add('dragging');
        const startX = e.clientX, startY = e.clientY;
        const ox = it.x, oy = it.y, ow = it.w, oh = it.h;

        window.onmousemove = (me) => {
          const dx = Math.round((me.clientX - startX) / sx());
          const dy = Math.round((me.clientY - startY) / sy());
          if (is_rsz) {
            it.w = Math.max(80, Math.min(state.width - it.x, ow + dx));
            it.h = Math.max(60, Math.min(state.height - it.y, oh + dy));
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
        };
      };

      ov.onmousedown = (e) => start_drag(e, false);

      const rsz = document.createElement('div');
      rsz.className = 'rsz';
      rsz.onmousedown = (e) => start_drag(e, true);

      el.appendChild(ov);
      el.appendChild(rsz);
      st.appendChild(el);
    });
  }

  function close_modal() {
    document.getElementById('modal-bg').classList.remove('open');
  }

  function save_modal_item(i) {
    const it = state.items[i];
    if (it) {
      it.type = document.getElementById('m-type').value;
      it.target = document.getElementById('m-target').value;
      it.schedule_mode = document.getElementById('m-sched').value;
      it.start_dt = document.getElementById('m-start').value;
      it.end_dt = document.getElementById('m-end').value;
      it.x = +document.getElementById('m-x').value;
      it.y = +document.getElementById('m-y').value;
      it.w = Math.max(80, +document.getElementById('m-w').value);
      it.h = Math.max(60, +document.getElementById('m-h').value);
    }
    close_modal();
    apply_state();
  }

  function open_item_modal(i) {
    const it = state.items[i];
    if (!it) return;
    const accept = it.type === 'image' ? 'image/*' : '.html,.htm';
    const box = document.getElementById('modal-box');
    box.innerHTML = `
      <div class="modal-hdr">
        <span>Настройки элемента #${i + 1}</span>
        <button onclick="close_modal()">✕</button>
      </div>
      <div class="row"><label>Тип:</label>
        <select id="m-type">
          <option value="url">Ссылка (URL)</option>
          <option value="file">HTML файл</option>
          <option value="image">Картинка</option>
        </select>
      </div>
      <div class="row"><label>${it.type==='url'?'URL:':'Файл:'}</label>
        <input type="text" id="m-target">
      </div>
      ${it.type !== 'url' ? `
      <div class="row"><label>Загрузить:</label>
        <input type="file" id="m-upload" accept="${accept}">
      </div>` : ''}
      <div class="row"><label>Показ:</label>
        <select id="m-sched">
          <option value="always">Всегда</option>
          <option value="range">По расписанию</option>
        </select>
      </div>
      <div id="m-sched-box" style="display:${it.schedule_mode==='range'?'flex':'none'};flex-direction:column;gap:8px;">
        <div class="row"><label>Начало:</label><input type="datetime-local" id="m-start"></div>
        <div class="row"><label>Конец:</label><input type="datetime-local" id="m-end"></div>
      </div>
      <div class="row"><label>Позиция:</label>
        X:<input class="num" type="number" id="m-x">
        Y:<input class="num" type="number" id="m-y">
      </div>
      <div class="row"><label>Размер:</label>
        W:<input class="num" type="number" id="m-w">
        H:<input class="num" type="number" id="m-h">
      </div>
      <div class="modal-foot">
        <button class="danger" onclick="del_item(${i})">Удалить</button>
        <button class="primary" onclick="save_modal_item(${i})">Сохранить</button>
      </div>
    `;

    document.getElementById('m-type').value = it.type;
    document.getElementById('m-target').value = it.target;
    document.getElementById('m-sched').value = it.schedule_mode || 'always';
    document.getElementById('m-start').value = it.start_dt || '';
    document.getElementById('m-end').value = it.end_dt || '';
    document.getElementById('m-x').value = it.x;
    document.getElementById('m-y').value = it.y;
    document.getElementById('m-w').value = it.w;
    document.getElementById('m-h').value = it.h;

    document.getElementById('modal-bg').classList.add('open');

    document.getElementById('m-type').onchange = (e) => {
      it.type = e.target.value;
      render_stage();
      open_item_modal(i);
    };
    document.getElementById('m-target').oninput = (e) => {
      it.target = e.target.value;
      update_block_geom(i);
    };
    document.getElementById('m-sched').onchange = (e) => {
      it.schedule_mode = e.target.value;
      document.getElementById('m-sched-box').style.display = it.schedule_mode === 'range' ? 'flex' : 'none';
      update_block_geom(i);
    };
    document.getElementById('m-start').onchange = (e) => { it.start_dt = e.target.value; update_block_geom(i); };
    document.getElementById('m-start').oninput = (e) => { it.start_dt = e.target.value; update_block_geom(i); };
    document.getElementById('m-end').onchange = (e) => { it.end_dt = e.target.value; update_block_geom(i); };
    document.getElementById('m-end').oninput = (e) => { it.end_dt = e.target.value; update_block_geom(i); };

    const up = document.getElementById('m-upload');
    if (up) {
      up.onchange = (e) => {
        upload_file(e.target.files[0], (p) => {
          it.target = p;
          document.getElementById('m-target').value = p;
          render_stage();
        });
      };
    }
    document.getElementById('m-x').oninput = (e) => { it.x = +e.target.value; update_block_geom(i); };
    document.getElementById('m-y').oninput = (e) => { it.y = +e.target.value; update_block_geom(i); };
    document.getElementById('m-w').oninput = (e) => { it.w = Math.max(80, +e.target.value); update_block_geom(i); };
    document.getElementById('m-h').oninput = (e) => { it.h = Math.max(60, +e.target.value); update_block_geom(i); };
  }

  function open_screen_modal() {
    const box = document.getElementById('modal-box');
    box.innerHTML = `
      <div class="modal-hdr">
        <span>Настройки экрана и фона</span>
        <button onclick="close_modal()">✕</button>
      </div>
      <div class="row"><label>Фон:</label>
        <input type="text" id="m-bg">
      </div>
      <div class="row"><label>Загрузить:</label>
        <input type="file" id="m-up-bg" accept="image/*">
      </div>
      <div class="row"><label>Сетка:</label>
        W:<input class="num" type="number" id="m-sw">
        H:<input class="num" type="number" id="m-sh">
      </div>
      <div class="modal-foot">
        <span></span>
        <button class="primary" onclick="close_modal();apply_state();">Сохранить</button>
      </div>
    `;
    document.getElementById('m-bg').value = state.background;
    document.getElementById('m-sw').value = state.width;
    document.getElementById('m-sh').value = state.height;
    document.getElementById('modal-bg').classList.add('open');

    document.getElementById('m-bg').oninput = (e) => {
      state.background = e.target.value;
      document.getElementById('stage').style.backgroundImage = `url('${media_url(state.background)}')`;
    };
    document.getElementById('m-up-bg').onchange = (e) => {
      upload_file(e.target.files[0], (p) => {
        state.background = p;
        document.getElementById('m-bg').value = p;
        document.getElementById('stage').style.backgroundImage = `url('${media_url(p)}')`;
      });
    };
    document.getElementById('m-sw').onchange = (e) => { state.width = Math.max(640, +e.target.value); render_stage(); };
    document.getElementById('m-sh').onchange = (e) => { state.height = Math.max(480, +e.target.value); render_stage(); };
  }

  async function apply_state() {
    state.items.forEach((it, i) => {
      if (it.type === 'image') return;
      const ifr = document.querySelector('#blk-' + i + ' iframe');
      if (!ifr) return;
      try {
        const href = ifr.contentWindow.location.href;
        if (href && href !== 'about:blank') {
          if (it.type === 'file' && href.includes('/media/')) {
            it.target = decodeURIComponent(href.split('/media/')[1]);
          } else if (it.type === 'url' && (href.startsWith('http://') || href.startsWith('https://'))) {
            it.target = href;
          }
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
        encodeURIComponent(it.end_dt || '')
      ].join('|'));
    });
    const r = await fetch('/api/apply', { method: 'POST', body: lines.join('\n') });
    if (r.ok) {
      show_status('Сохранено!');
      render_stage();
    } else {
      show_status('Ошибка сохранения');
    }
  }

  async function reboot_pc() {
    if (!confirm('Точно перезагрузить компьютер, на котором запущена панель?')) return;
    await fetch('/api/reboot', { method: 'POST' });
    show_status('Команда перезагрузки отправлена...');
  }

  window.onresize = () => render_stage();
  setInterval(() => state.items.forEach((_, i) => update_block_geom(i)), 15000);
  load_state();
</script>
</body>
</html>
)html";
}

void
http_server_loop(int port, std::string base_dir)
{
#ifdef _WIN32
    WSADATA wsa;
    WSAStartup(MAKEWORD(2, 2), &wsa);
#endif

    sock_t srv = socket(AF_INET, SOCK_STREAM, 0);
    if (srv == INVALID_SOCK) return;

    int opt = 1;
    setsockopt(srv, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char*>(&opt), sizeof(opt));

    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    addr.sin_port = htons(static_cast<uint16_t>(port));

    if (bind(srv, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) < 0) {
        CLOSE_SOCK(srv);
        return;
    }
    listen(srv, 16);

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

        if (hdr_end != std::string::npos) {
            std::string hdrs = req.substr(0, hdr_end);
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

        std::string expected_auth;
        {
            std::lock_guard<std::mutex> lock(state_mtx);
            if (!global_cfg.auth_pass.empty()) {
                expected_auth = "Basic " + base64_encode(global_cfg.auth_user + ":" + global_cfg.auth_pass);
            }
        }

        if (!expected_auth.empty() && hdr_end != std::string::npos) {
            std::string hdrs = req.substr(0, hdr_end);
            std::string low_hdrs = hdrs;
            std::transform(low_hdrs.begin(), low_hdrs.end(), low_hdrs.begin(),
                           [](unsigned char c) { return static_cast<char>(std::tolower(c)); });

            bool authed = false;
            size_t apos = low_hdrs.find("authorization:");
            if (apos != std::string::npos) {
                size_t line_end = hdrs.find("\r\n", apos);
                std::string val = hdrs.substr(apos + 14, line_end - (apos + 14));
                while (!val.empty() && (val.front() == ' ' || val.front() == '\t')) val.erase(val.begin());
                if (val == expected_auth) authed = true;
            }

            if (!authed) {
                std::string unauth =
                    "HTTP/1.1 401 Unauthorized\r\n"
                    "WWW-Authenticate: Basic realm=\"MinimalCefWorkspace\"\r\n"
                    "Content-Type: text/plain\r\n"
                    "Content-Length: 12\r\n"
                    "Connection: close\r\n\r\n"
                    "Unauthorized";
                send(cli, unauth.c_str(), static_cast<int>(unauth.size()), 0);
                CLOSE_SOCK(cli);
                continue;
            }
        }

        std::string status = "200 OK";
        std::string ctype = "text/html; charset=utf-8";
        std::string body;

        if (req.rfind("GET /api/state", 0) == 0) {
            ctype = "application/json; charset=utf-8";
            std::lock_guard<std::mutex> lock(state_mtx);
            body = serialize_state_json(global_cfg);
        } else if (req.rfind("POST /api/upload", 0) == 0 && hdr_end != std::string::npos) {
            size_t line_end = req.find("\r\n");
            std::string first_line = req.substr(0, line_end);
            std::string fname = "upload.bin";
            size_t npos = first_line.find("name=");
            if (npos != std::string::npos) {
                size_t endp = first_line.find_first_of(" &", npos + 5);
                fname = sanitize_filename(url_decode(first_line.substr(npos + 5, endp - (npos + 5))));
            }

            std::error_code ec;
            fs::create_directories(base_dir + "uploads", ec);
            std::string rel_path = "uploads/" + fname;
            std::ofstream out(base_dir + rel_path, std::ios::binary);
            out.write(req.data() + hdr_end + 4, static_cast<std::streamsize>(req.size() - (hdr_end + 4)));
            out.close();

            ctype = "application/json; charset=utf-8";
            body = "{\"path\":\"" + escape_json(rel_path) + "\"}";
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
                        it.w = std::max(80, std::atoi(pts[3].c_str()));
                        it.h = std::max(60, std::atoi(pts[4].c_str()));
                        it.target = url_decode(pts[5]);
                        if (pts.size() >= 7 && !pts[6].empty()) it.schedule_mode = pts[6];
                        if (pts.size() >= 8) it.start_dt = url_decode(pts[7]);
                        if (pts.size() >= 9) it.end_dt = url_decode(pts[8]);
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
        } else if (req.rfind("POST /api/reboot", 0) == 0) {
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
        } else {
            body = get_admin_html();
        }

        std::ostringstream resp;
        resp << "HTTP/1.1 " << status << "\r\n"
             << "Content-Type: " << ctype << "\r\n"
             << "Content-Length: " << body.size() << "\r\n"
             << "Connection: close\r\n\r\n";

        std::string hdr_out = resp.str();
        send(cli, hdr_out.c_str(), static_cast<int>(hdr_out.size()), 0);
        if (!body.empty()) {
            send(cli, body.data(), static_cast<int>(body.size()), 0);
        }
        CLOSE_SOCK(cli);
    }

    CLOSE_SOCK(srv);
}

GLuint
load_image_texture(const std::string& full_path)
{
    int w = 0, h = 0, ch = 0;
    unsigned char* data = stbi_load(full_path.c_str(), &w, &h, &ch, 4);
    if (!data) return 0;

    GLuint tex = 0;
    glGenTextures(1, &tex);
    glBindTexture(GL_TEXTURE_2D, tex);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, data);
    stbi_image_free(data);
    return tex;
}

GLuint
load_background(const std::string& dir, const std::string& preferred)
{
    std::vector<std::string> names = {
        preferred, "background.png", "background.jpg", "background.jpeg", "background.bmp"
    };

    for (const auto& name : names) {
        if (name.empty()) continue;
        GLuint tex = load_image_texture(resolve_path(dir, name));
        if (tex) return tex;
    }

    int w = 64, h = 64;
    std::vector<unsigned char> buf(w * h * 4);
    for (int i = 0; i < w * h; ++i) {
        buf[i * 4 + 0] = 36;
        buf[i * 4 + 1] = 40;
        buf[i * 4 + 2] = 48;
        buf[i * 4 + 3] = 255;
    }
    GLuint tex = 0;
    glGenTextures(1, &tex);
    glBindTexture(GL_TEXTURE_2D, tex);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, buf.data());
    return tex;
}

void
draw_quad_tex(GLuint tex, int x, int y, int w, int h)
{
    if (!tex) return;
    glEnable(GL_TEXTURE_2D);
    glBindTexture(GL_TEXTURE_2D, tex);
    glColor4f(1.0f, 1.0f, 1.0f, 1.0f);

    float x1 = static_cast<float>(x);
    float y1 = static_cast<float>(y);
    float x2 = static_cast<float>(x + w);
    float y2 = static_cast<float>(y + h);

    glBegin(GL_QUADS);
        glTexCoord2f(0.0f, 0.0f); glVertex2f(x1, y1);
        glTexCoord2f(1.0f, 0.0f); glVertex2f(x2, y1);
        glTexCoord2f(1.0f, 1.0f); glVertex2f(x2, y2);
        glTexCoord2f(0.0f, 1.0f); glVertex2f(x1, y2);
    glEnd();
    glDisable(GL_TEXTURE_2D);
}

class app_config : public CefApp {
public:
    void OnBeforeCommandLineProcessing(
        const CefString& process_type,
        CefRefPtr<CefCommandLine> cmd) override
    {
        cmd->AppendSwitchWithValue("renderer-process-limit", "4");
        cmd->AppendSwitch("process-per-site");
        cmd->AppendSwitchWithValue("js-flags", "--lite-mode");
        cmd->AppendSwitch("allow-file-access-from-files");
        cmd->AppendSwitch("disable-gpu");
        cmd->AppendSwitch("disable-gpu-compositing");
        cmd->AppendSwitch("disable-gpu-sandbox");
    }

    IMPLEMENT_REFCOUNTING(app_config);
};

class panel_item : public CefClient,
                   public CefRenderHandler,
                   public CefLifeSpanHandler,
                   public CefLoadHandler,
                   public CefDisplayHandler {
public:
    item_spec m_spec;
    int m_x = 0, m_y = 0;
    int m_w = 400, m_h = 300;
    bool m_visible = true;

    GLuint m_tex = 0;
    int m_tex_w = 400, m_tex_h = 300;

    std::vector<GLuint> m_gif_frames;
    std::vector<int> m_gif_delays;
    size_t m_gif_idx = 0;
    std::chrono::steady_clock::time_point m_gif_last;

    std::mutex m_mtx;
    std::vector<uint8_t> m_buf;
    bool m_updated = false;

    CefRefPtr<CefBrowser> m_browser;

    panel_item(const item_spec& spec, int px, int py, int pw, int ph, const std::string& img_path = "")
        : m_spec(spec), m_x(px), m_y(py), m_w(pw), m_h(ph), m_tex_w(pw), m_tex_h(ph)
    {
        if (m_spec.type == "image") {
            std::string low = img_path;
            std::transform(low.begin(), low.end(), low.begin(),
                           [](unsigned char c) { return static_cast<char>(std::tolower(c)); });

            if (low.ends_with(".gif")) {
                std::ifstream in(img_path, std::ios::binary);
                if (in.is_open()) {
                    std::vector<unsigned char> raw((std::istreambuf_iterator<char>(in)), {});
                    int* delays = nullptr;
                    int w = 0, h = 0, frames = 0, comp = 0;
                    unsigned char* data = stbi_load_gif_from_memory(
                        raw.data(), static_cast<int>(raw.size()), &delays, &w, &h, &frames, &comp, 4);
                    if (data && frames > 0) {
                        size_t stride = static_cast<size_t>(w) * static_cast<size_t>(h) * 4;
                        for (int f = 0; f < frames; ++f) {
                            GLuint t = 0;
                            glGenTextures(1, &t);
                            glBindTexture(GL_TEXTURE_2D, t);
                            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
                            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
                            glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
                            glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, data + f * stride);
                            m_gif_frames.push_back(t);
                            int d = (delays && delays[f] > 0) ? delays[f] : 100;
                            m_gif_delays.push_back(d);
                        }
                        m_tex = m_gif_frames[0];
                        m_gif_last = std::chrono::steady_clock::now();
                        stbi_image_free(data);
                        if (delays) stbi_image_free(delays);
                    }
                }
            }
            if (!m_tex) {
                m_tex = load_image_texture(img_path);
            }
        } else {
            m_buf.resize(static_cast<size_t>(m_w) * static_cast<size_t>(m_h) * 4, 240);
            glGenTextures(1, &m_tex);
            glBindTexture(GL_TEXTURE_2D, m_tex);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
            glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
            glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, m_w, m_h, 0, GL_BGRA, GL_UNSIGNED_BYTE, m_buf.data());
        }
    }

    ~panel_item()
    {
        if (!m_gif_frames.empty()) {
            glDeleteTextures(static_cast<GLsizei>(m_gif_frames.size()), m_gif_frames.data());
        } else if (m_tex) {
            glDeleteTextures(1, &m_tex);
        }
    }

    bool hit(int px, int py) const
    {
        if (!m_visible) return false;
        return px >= m_x && px < (m_x + m_w) && py >= m_y && py < (m_y + m_h);
    }

    void update_tex()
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
        if (!m_updated || m_buf.empty()) return;
        glBindTexture(GL_TEXTURE_2D, m_tex);
        glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, m_tex_w, m_tex_h, 0, GL_BGRA, GL_UNSIGNED_BYTE, m_buf.data());
        m_updated = false;
    }

    CefRefPtr<CefRenderHandler> GetRenderHandler() override { return this; }
    CefRefPtr<CefLifeSpanHandler> GetLifeSpanHandler() override { return this; }
    CefRefPtr<CefLoadHandler> GetLoadHandler() override { return this; }
    CefRefPtr<CefDisplayHandler> GetDisplayHandler() override { return this; }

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
        int popup_id,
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
        if (frame->IsMain()) {
            b->GetHost()->WasResized();
            b->GetHost()->Invalidate(PET_VIEW);
        }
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
        std::lock_guard<std::mutex> lock(m_mtx);
        m_tex_w = pw;
        m_tex_h = ph;
        m_buf.resize(static_cast<size_t>(pw) * static_cast<size_t>(ph) * 4);
        std::memcpy(m_buf.data(), buffer, m_buf.size());
        m_updated = true;
    }

    IMPLEMENT_REFCOUNTING(panel_item);
};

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

    CefSettings settings;
    settings.windowless_rendering_enabled = true;
    settings.no_sandbox = true;
    if (!CefInitialize(main_args, settings, app, nullptr)) return -1;

    SDL_Init(SDL_INIT_VIDEO);

    char* base_ptr = SDL_GetBasePath();
    std::string base_dir = base_ptr ? base_ptr : "./";
    if (base_ptr) SDL_free(base_ptr);
    for (char& c : base_dir) if (c == '\\') c = '/';

    {
        std::ofstream df(base_dir + "demo_local.html");
        df << "<!DOCTYPE html><html><body style='background:#f5f5f5;color:#222;font-family:sans-serif;padding:20px;'>"
              "<h3>Локальный файл (demo_local.html)</h3><p>Управляется через Web-панель.</p></body></html>";
    }

    {
        std::lock_guard<std::mutex> lock(state_mtx);
        global_cfg = load_config(base_dir);
    }

    int port = global_cfg.port;

    SDL_Window* window = SDL_CreateWindow(
        "Workspace",
        SDL_WINDOWPOS_UNDEFINED, SDL_WINDOWPOS_UNDEFINED,
        0, 0,
        SDL_WINDOW_OPENGL | SDL_WINDOW_SHOWN | SDL_WINDOW_FULLSCREEN_DESKTOP | SDL_WINDOW_BORDERLESS | SDL_WINDOW_ALLOW_HIGHDPI
    );

    SDL_GLContext gl_ctx = SDL_GL_CreateContext(window);
    SDL_GL_SetSwapInterval(1);

    int draw_w = 1920, draw_h = 1080;
    SDL_GL_GetDrawableSize(window, &draw_w, &draw_h);

    GLuint bg_tex = load_background(base_dir, global_cfg.background);
    std::vector<CefRefPtr<panel_item>> panels;

    auto rebuild_panels = [&](const app_settings& cfg) {
        for (auto& p : panels) {
            if (p->m_browser) p->m_browser->GetHost()->CloseBrowser(true);
        }
        panels.clear();

        SDL_GL_GetDrawableSize(window, &draw_w, &draw_h);
        if (bg_tex) glDeleteTextures(1, &bg_tex);
        bg_tex = load_background(base_dir, cfg.background);

        std::string now_iso = current_local_iso_minute();

        for (const auto& it : cfg.items) {
            int px = static_cast<int>(std::lround(static_cast<double>(it.x) * draw_w / cfg.width));
            int py = static_cast<int>(std::lround(static_cast<double>(it.y) * draw_h / cfg.height));
            int pw = std::max(80, static_cast<int>(std::lround(static_cast<double>(it.w) * draw_w / cfg.width)));
            int ph = std::max(60, static_cast<int>(std::lround(static_cast<double>(it.h) * draw_h / cfg.height)));

            if (it.type == "image") {
                CefRefPtr<panel_item> item = new panel_item(it, px, py, pw, ph, resolve_path(base_dir, it.target));
                item->m_visible = is_item_active(it, now_iso);
                panels.push_back(item);
            } else {
                CefRefPtr<panel_item> item = new panel_item(it, px, py, pw, ph);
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
        SDL_GL_GetDrawableSize(window, &draw_w, &draw_h);
        out_x = (win_w > 0) ? (raw_x * draw_w / win_w) : raw_x;
        out_y = (win_h > 0) ? (raw_y * draw_h / win_h) : raw_y;
    };

    auto find_target_panel = [&](int mx, int my) -> CefRefPtr<panel_item> {
        for (int i = static_cast<int>(panels.size()) - 1; i >= 0; --i) {
            if (panels[i]->hit(mx, my)) return panels[i];
        }
        return nullptr;
    };

    auto last_sched_check = std::chrono::steady_clock::now();
    bool running = true;

    while (running) {
        {
            bool need_reload = false;
            app_settings cfg_copy;
            {
                std::lock_guard<std::mutex> lock(state_mtx);
                if (reload_requested) {
                    reload_requested = false;
                    need_reload = true;
                    cfg_copy = global_cfg;
                }
            }
            if (need_reload) {
                rebuild_panels(cfg_copy);
            }
        }

        auto now_tp = std::chrono::steady_clock::now();
        if (std::chrono::duration_cast<std::chrono::seconds>(now_tp - last_sched_check).count() >= 1) {
            last_sched_check = now_tp;
            std::string now_iso = current_local_iso_minute();
            for (auto& p : panels) {
                p->m_visible = is_item_active(p->m_spec, now_iso);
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
                        if (p->m_browser) p->m_browser->Reload();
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

        SDL_GL_GetDrawableSize(window, &draw_w, &draw_h);
        glViewport(0, 0, draw_w, draw_h);
        glMatrixMode(GL_PROJECTION);
        glLoadIdentity();
        glOrtho(0.0, draw_w, draw_h, 0.0, -1.0, 1.0);
        glMatrixMode(GL_MODELVIEW);
        glLoadIdentity();

        glClearColor(0.14f, 0.16f, 0.19f, 1.0f);
        glClear(GL_COLOR_BUFFER_BIT);

        draw_quad_tex(bg_tex, 0, 0, draw_w, draw_h);
        for (auto& p : panels) {
            if (!p->m_visible) continue;
            p->update_tex();
            draw_quad_tex(p->m_tex, p->m_x, p->m_y, p->m_w, p->m_h);
        }

        SDL_GL_SwapWindow(window);
    }

    server_running = false;
    if (bg_tex) glDeleteTextures(1, &bg_tex);
    for (auto& p : panels) {
        if (p->m_browser) p->m_browser->GetHost()->CloseBrowser(true);
    }
    panels.clear();
    CefShutdown();
    SDL_GL_DeleteContext(gl_ctx);
    SDL_DestroyWindow(window);
    SDL_Quit();
    return 0;
}