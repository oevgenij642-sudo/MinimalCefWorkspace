#include <iostream>
#include <vector>
#include <string>
#include <sstream>
#include <fstream>
#include <mutex>
#include <thread>
#include <atomic>
#include <algorithm>
#include <cstring>
#include <cstdio>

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
#include "include/wrapper/cef_helpers.h"

struct item_spec {
    std::string type;
    int x = 0;
    int y = 0;
    int w = 400;
    int h = 300;
    std::string target;
};

struct app_settings {
    int port = 8080;
    int width = 1360;
    int height = 840;
    std::string background = "background.png";
    std::vector<item_spec> items;
};

std::mutex state_mtx;
app_settings global_cfg;
bool reload_requested = false;
std::atomic<bool> server_running{true};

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
    std::ofstream out(base_dir + "config.ini");
    out << "port=" << cfg.port << "\n"
        << "width=" << cfg.width << "\n"
        << "height=" << cfg.height << "\n"
        << "background=" << cfg.background << "\n";
    for (const auto& it : cfg.items) {
        out << "item=" << it.type << "|" << it.x << "|" << it.y << "|"
            << it.w << "|" << it.h << "|" << it.target << "\n";
    }
}

app_settings
load_config(const std::string& base_dir)
{
    app_settings cfg;
    std::string path = base_dir + "config.ini";
    std::ifstream in(path);

    if (!in.is_open()) {
        cfg.items = {
            {"url",   20,  20, 650, 390, "https://www.google.com"},
            {"file",  690, 20, 650, 390, "demo_local.html"},
            {"image", 20, 430, 650, 390, "background.png"},
            {"url",   690, 430, 650, 390, "https://www.wikipedia.org"}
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
        else if (key == "item") {
            std::stringstream ss(val);
            std::string part;
            std::vector<std::string> parts;
            while (std::getline(ss, part, '|')) {
                parts.push_back(part);
            }
            if (parts.size() >= 6) {
                item_spec it;
                it.type = parts[0];
                it.x = std::atoi(parts[1].c_str());
                it.y = std::atoi(parts[2].c_str());
                it.w = std::max(80, std::atoi(parts[3].c_str()));
                it.h = std::max(60, std::atoi(parts[4].c_str()));
                it.target = parts[5];
                for (size_t i = 6; i < parts.size(); ++i) {
                    it.target += "|" + parts[i];
                }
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
           << ",\"target\":\"" << escape_json(it.target) << "\"}";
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
  body {
    margin: 0; padding: 16px;
    background: #1e1e1e; color: #e4e4e4;
    font-family: Tahoma, Arial, sans-serif; font-size: 13px;
  }
  .bar {
    display: flex; align-items: center; justify-content: space-between;
    background: #2a2a2a; border: 1px solid #444; padding: 10px 14px;
    border-radius: 4px; margin-bottom: 14px;
  }
  .bar h2 { margin: 0; font-size: 16px; }
  .btns { display: flex; gap: 8px; }
  button {
    padding: 6px 12px; background: #3b3b3b; color: #fff;
    border: 1px solid #666; border-radius: 3px; cursor: pointer; font-size: 12px;
  }
  button:hover { background: #4a4a4a; }
  button.primary { background: #2d6da3; border-color: #4b8ec7; font-weight: bold; }
  button.primary:hover { background: #377db8; }
  button.danger { background: #7a2e2e; border-color: #a34242; }
  .layout { display: flex; gap: 16px; align-items: flex-start; }
  .stage-wrap {
    background: #141414; border: 1px solid #444; padding: 10px; border-radius: 4px;
  }
  #stage {
    position: relative; background: #2c313a; border: 1px solid #666;
    overflow: hidden; user-select: none;
  }
  .blk {
    position: absolute; border: 2px solid #5aa2e0;
    background: rgba(90, 162, 224, 0.22);
    color: #fff; font-size: 11px; padding: 4px;
    cursor: move; overflow: hidden;
  }
  .blk.sel { border-color: #f0b429; background: rgba(240, 180, 41, 0.28); z-index: 10; }
  .blk .rsz {
    position: absolute; right: 0; bottom: 0; width: 12px; height: 12px;
    background: #f0b429; cursor: nwse-resize;
  }
  .side {
    width: 380px; background: #2a2a2a; border: 1px solid #444;
    padding: 12px; border-radius: 4px; display: flex; flex-direction: column; gap: 10px;
  }
  .card {
    background: #222; border: 1px solid #3d3d3d; padding: 10px; border-radius: 3px;
    display: flex; flex-direction: column; gap: 8px;
  }
  .row { display: flex; gap: 6px; align-items: center; }
  .row label { width: 72px; color: #bbb; font-size: 12px; }
  input, select {
    flex: 1; padding: 5px 7px; background: #181818; color: #fff;
    border: 1px solid #555; border-radius: 2px; font-family: Consolas, monospace; font-size: 12px;
  }
  .num { width: 70px; flex: none; }
  #status { font-size: 12px; color: #7cd992; }
</style>
</head>
<body>
  <div class="bar">
    <h2>Web-панель управления экраном</h2>
    <div class="btns">
      <span id="status"></span>
      <button onclick="add_item('url')">+ Ссылка</button>
      <button onclick="add_item('file')">+ HTML файл</button>
      <button onclick="add_item('image')">+ Картинка</button>
      <button class="primary" onclick="apply_state()">Применить и сохранить</button>
    </div>
  </div>

  <div class="layout">
    <div class="stage-wrap">
      <div id="stage"></div>
    </div>
    <div class="side" id="editor"></div>
  </div>

<script>
  let state = { width: 1360, height: 840, background: 'background.png', items: [] };
  let sel_idx = 0;
  const SCALE = 0.62;

  async function load_state() {
    const r = await fetch('/api/state');
    state = await r.json();
    render();
  }

  function add_item(type) {
    const def = type === 'url' ? 'https://example.com' : (type === 'file' ? 'demo_local.html' : 'background.png');
    state.items.push({ type, x: 40, y: 40, w: 420, h: 300, target: def });
    sel_idx = state.items.length - 1;
    render();
  }

  function del_item(i) {
    state.items.splice(i, 1);
    sel_idx = Math.max(0, Math.min(sel_idx, state.items.length - 1));
    render();
  }

  function render() {
    const st = document.getElementById('stage');
    st.style.width = Math.round(state.width * SCALE) + 'px';
    st.style.height = Math.round(state.height * SCALE) + 'px';
    st.innerHTML = '';

    state.items.forEach((it, i) => {
      const el = document.createElement('div');
      el.className = 'blk' + (i === sel_idx ? ' sel' : '');
      el.style.left = Math.round(it.x * SCALE) + 'px';
      el.style.top = Math.round(it.y * SCALE) + 'px';
      el.style.width = Math.round(it.w * SCALE) + 'px';
      el.style.height = Math.round(it.h * SCALE) + 'px';
      el.innerHTML = `<b>#${i + 1} [${it.type}]</b><br>${it.target}<div class="rsz"></div>`;

      el.onmousedown = (e) => {
        e.stopPropagation();
        sel_idx = i;
        render_editor();
        document.querySelectorAll('.blk').forEach((b, idx) => b.className = 'blk' + (idx === i ? ' sel' : ''));

        const is_rsz = e.target.className === 'rsz';
        const sx = e.clientX, sy = e.clientY;
        const ox = it.x, oy = it.y, ow = it.w, oh = it.h;

        window.onmousemove = (me) => {
          const dx = Math.round((me.clientX - sx) / SCALE);
          const dy = Math.round((me.clientY - sy) / SCALE);
          if (is_rsz) {
            it.w = Math.max(80, Math.min(state.width - it.x, ow + dx));
            it.h = Math.max(60, Math.min(state.height - it.y, oh + dy));
          } else {
            it.x = Math.max(0, Math.min(state.width - it.w, ox + dx));
            it.y = Math.max(0, Math.min(state.height - it.h, oy + dy));
          }
          el.style.left = Math.round(it.x * SCALE) + 'px';
          el.style.top = Math.round(it.y * SCALE) + 'px';
          el.style.width = Math.round(it.w * SCALE) + 'px';
          el.style.height = Math.round(it.h * SCALE) + 'px';
          render_editor();
        };
        window.onmouseup = () => { window.onmousemove = null; window.onmouseup = null; };
      };
      st.appendChild(el);
    });

    render_editor();
  }

  function render_editor() {
    const ed = document.getElementById('editor');
    let html = `
      <div class="card">
        <b>Общие настройки экрана</b>
        <div class="row"><label>Фон:</label><input value="${state.background}" oninput="state.background=this.value"></div>
        <div class="row"><label>Размер:</label>
          <input class="num" type="number" value="${state.width}" oninput="state.width=+this.value;render()"> x
          <input class="num" type="number" value="${state.height}" oninput="state.height=+this.value;render()">
        </div>
      </div>
    `;

    if (state.items[sel_idx]) {
      const it = state.items[sel_idx];
      html += `
        <div class="card">
          <div class="row" style="justify-content:space-between;">
            <b>Элемент #${sel_idx + 1}</b>
            <button class="danger" onclick="del_item(${sel_idx})">Удалить</button>
          </div>
          <div class="row"><label>Тип:</label>
            <select onchange="state.items[${sel_idx}].type=this.value;render()">
              <option value="url" ${it.type==='url'?'selected':''}>Ссылка (URL)</option>
              <option value="file" ${it.type==='file'?'selected':''}>Локальный HTML</option>
              <option value="image" ${it.type==='image'?'selected':''}>Картинка (PNG/JPG)</option>
            </select>
          </div>
          <div class="row"><label>Путь / URL:</label>
            <input value="${it.target}" oninput="state.items[${sel_idx}].target=this.value;render()">
          </div>
          <div class="row"><label>Позиция:</label>
            X: <input class="num" type="number" value="${it.x}" oninput="state.items[${sel_idx}].x=+this.value;render()">
            Y: <input class="num" type="number" value="${it.y}" oninput="state.items[${sel_idx}].y=+this.value;render()">
          </div>
          <div class="row"><label>Размер:</label>
            W: <input class="num" type="number" value="${it.w}" oninput="state.items[${sel_idx}].w=+this.value;render()">
            H: <input class="num" type="number" value="${it.h}" oninput="state.items[${sel_idx}].h=+this.value;render()">
          </div>
        </div>
      `;
    }
    ed.innerHTML = html;
  }

  async function apply_state() {
    const lines = [
      'width=' + state.width,
      'height=' + state.height,
      'background=' + encodeURIComponent(state.background)
    ];
    state.items.forEach(it => {
      lines.push('item=' + [it.type, it.x, it.y, it.w, it.h, encodeURIComponent(it.target)].join('|'));
    });

    const r = await fetch('/api/apply', { method: 'POST', body: lines.join('\n') });
    if (r.ok) {
      const st = document.getElementById('status');
      st.textContent = 'Применено!';
      setTimeout(() => st.textContent = '', 2000);
    }
  }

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
    addr.sin_addr.s_addr = INADDR_ANY;
    addr.sin_port = htons(static_cast<uint16_t>(port));

    if (bind(srv, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) < 0) {
        CLOSE_SOCK(srv);
        return;
    }
    listen(srv, 8);

    while (server_running) {
        sock_t cli = accept(srv, nullptr, nullptr);
        if (cli == INVALID_SOCK) continue;

        std::string req;
        char buf[4096];
        int n = recv(cli, buf, sizeof(buf) - 1, 0);
        if (n > 0) {
            buf[n] = '\0';
            req = buf;
        }

        size_t hdr_end = req.find("\r\n\r\n");
        if (hdr_end != std::string::npos) {
            size_t cl_pos = req.find("Content-Length:");
            if (cl_pos != std::string::npos) {
                int content_len = std::atoi(req.c_str() + cl_pos + 15);
                while (static_cast<int>(req.size() - (hdr_end + 4)) < content_len) {
                    int m = recv(cli, buf, sizeof(buf) - 1, 0);
                    if (m <= 0) break;
                    buf[m] = '\0';
                    req += buf;
                }
            }
        }

        std::string status = "200 OK";
        std::string ctype = "text/html; charset=utf-8";
        std::string body;

        if (req.rfind("GET /api/state", 0) == 0) {
            ctype = "application/json; charset=utf-8";
            std::lock_guard<std::mutex> lock(state_mtx);
            body = serialize_state_json(global_cfg);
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
                    std::stringstream is(v);
                    std::string p;
                    std::vector<std::string> pts;
                    while (std::getline(is, p, '|')) pts.push_back(p);
                    if (pts.size() >= 6) {
                        item_spec it;
                        it.type = pts[0];
                        it.x = std::atoi(pts[1].c_str());
                        it.y = std::atoi(pts[2].c_str());
                        it.w = std::max(80, std::atoi(pts[3].c_str()));
                        it.h = std::max(60, std::atoi(pts[4].c_str()));
                        it.target = url_decode(pts[5]);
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
        } else {
            body = get_admin_html();
        }

        std::ostringstream resp;
        resp << "HTTP/1.1 " << status << "\r\n"
             << "Content-Type: " << ctype << "\r\n"
             << "Content-Length: " << body.size() << "\r\n"
             << "Connection: close\r\n\r\n"
             << body;

        std::string out = resp.str();
        send(cli, out.c_str(), static_cast<int>(out.size()), 0);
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
                   public CefLoadHandler {
public:
    std::string m_type;
    int m_x = 0, m_y = 0;
    int m_w = 400, m_h = 300;
    GLuint m_tex = 0;

    std::mutex m_mtx;
    std::vector<uint8_t> m_buf;
    bool m_updated = false;

    CefRefPtr<CefBrowser> m_browser;

    panel_item(const std::string& type, int px, int py, int pw, int ph, const std::string& img_path = "")
        : m_type(type), m_x(px), m_y(py), m_w(pw), m_h(ph)
    {
        if (m_type == "image") {
            m_tex = load_image_texture(img_path);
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
        if (m_tex) glDeleteTextures(1, &m_tex);
    }

    bool hit(int px, int py) const
    {
        return px >= m_x && px < (m_x + m_w) && py >= m_y && py < (m_y + m_h);
    }

    void update_tex()
    {
        if (m_type == "image") return;
        std::lock_guard<std::mutex> lock(m_mtx);
        if (!m_updated || m_buf.empty()) return;
        glBindTexture(GL_TEXTURE_2D, m_tex);
        glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, m_w, m_h, 0, GL_BGRA, GL_UNSIGNED_BYTE, m_buf.data());
        m_updated = false;
    }

    CefRefPtr<CefRenderHandler> GetRenderHandler() override { return this; }
    CefRefPtr<CefLifeSpanHandler> GetLifeSpanHandler() override { return this; }
    CefRefPtr<CefLoadHandler> GetLoadHandler() override { return this; }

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
        m_w = pw;
        m_h = ph;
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

    int screen_w = global_cfg.width;
    int screen_h = global_cfg.height;
    int port = global_cfg.port;

    SDL_Window* window = SDL_CreateWindow(
        "Workspace",
        SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED,
        screen_w, screen_h,
        SDL_WINDOW_OPENGL | SDL_WINDOW_SHOWN | SDL_WINDOW_ALLOW_HIGHDPI
    );
    SDL_SetWindowBordered(window, SDL_FALSE);

    SDL_GLContext gl_ctx = SDL_GL_CreateContext(window);
    SDL_GL_SetSwapInterval(1);

    GLuint bg_tex = load_background(base_dir, global_cfg.background);
    std::vector<CefRefPtr<panel_item>> panels;

    auto rebuild_panels = [&](const app_settings& cfg) {
        for (auto& p : panels) {
            if (p->m_browser) p->m_browser->GetHost()->CloseBrowser(true);
        }
        panels.clear();

        if (cfg.width != screen_w || cfg.height != screen_h) {
            screen_w = cfg.width;
            screen_h = cfg.height;
            SDL_SetWindowSize(window, screen_w, screen_h);
        }

        if (bg_tex) glDeleteTextures(1, &bg_tex);
        bg_tex = load_background(base_dir, cfg.background);

        for (const auto& it : cfg.items) {
            if (it.type == "image") {
                panels.push_back(new panel_item("image", it.x, it.y, it.w, it.h, resolve_path(base_dir, it.target)));
            } else {
                CefRefPtr<panel_item> item = new panel_item(it.type, it.x, it.y, it.w, it.h);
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
                int mx = ev.button.x;
                int my = ev.button.y;
                for (int i = static_cast<int>(panels.size()) - 1; i >= 0; --i) {
                    auto& p = panels[i];
                    if (p->hit(mx, my)) {
                        if (p->m_browser) {
                            CefMouseEvent cev;
                            cev.x = mx - p->m_x;
                            cev.y = my - p->m_y;
                            p->m_browser->GetHost()->SetFocus(true);
                            p->m_browser->GetHost()->SendMouseClickEvent(cev, MBT_LEFT, false, 1);
                        }
                        break;
                    }
                }
            }

            if (ev.type == SDL_MOUSEBUTTONUP && ev.button.button == SDL_BUTTON_LEFT) {
                int mx = ev.button.x;
                int my = ev.button.y;
                for (int i = static_cast<int>(panels.size()) - 1; i >= 0; --i) {
                    auto& p = panels[i];
                    if (p->hit(mx, my)) {
                        if (p->m_browser) {
                            CefMouseEvent cev;
                            cev.x = mx - p->m_x;
                            cev.y = my - p->m_y;
                            p->m_browser->GetHost()->SendMouseClickEvent(cev, MBT_LEFT, true, 1);
                        }
                        break;
                    }
                }
            }

            if (ev.type == SDL_MOUSEMOTION) {
                int mx = ev.motion.x;
                int my = ev.motion.y;
                for (int i = static_cast<int>(panels.size()) - 1; i >= 0; --i) {
                    auto& p = panels[i];
                    if (p->hit(mx, my)) {
                        if (p->m_browser) {
                            CefMouseEvent cev;
                            cev.x = mx - p->m_x;
                            cev.y = my - p->m_y;
                            p->m_browser->GetHost()->SendMouseMoveEvent(cev, false);
                        }
                        break;
                    }
                }
            }

            if (ev.type == SDL_MOUSEWHEEL) {
                int mx, my;
                SDL_GetMouseState(&mx, &my);
                for (int i = static_cast<int>(panels.size()) - 1; i >= 0; --i) {
                    auto& p = panels[i];
                    if (p->hit(mx, my)) {
                        if (p->m_browser) {
                            CefMouseEvent cev;
                            cev.x = mx - p->m_x;
                            cev.y = my - p->m_y;
                            p->m_browser->GetHost()->SendMouseWheelEvent(cev, ev.wheel.x * 120, ev.wheel.y * 120);
                        }
                        break;
                    }
                }
            }
        }

        CefDoMessageLoopWork();

        glViewport(0, 0, screen_w, screen_h);
        glMatrixMode(GL_PROJECTION);
        glLoadIdentity();
        glOrtho(0.0, screen_w, screen_h, 0.0, -1.0, 1.0);
        glMatrixMode(GL_MODELVIEW);
        glLoadIdentity();

        glClearColor(0.14f, 0.16f, 0.19f, 1.0f);
        glClear(GL_COLOR_BUFFER_BIT);

        draw_quad_tex(bg_tex, 0, 0, screen_w, screen_h);

        for (auto& p : panels) {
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