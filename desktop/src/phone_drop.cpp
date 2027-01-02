#include "phone_drop.hpp"
#include "common.hpp"
#include "net_traffic.hpp"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <netinet/in.h>
#include <openssl/rand.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <system_error>

namespace fs = std::filesystem;

namespace spinel::drop {

namespace {

std::string random_token(size_t len = 8) {
    static constexpr char kChars[] = "23456789ABCDEFGHJKLMNPQRSTUVWXYZabcdefghijkmnopqrstuvwxyz";
    constexpr size_t kN = sizeof(kChars) - 1;
    std::vector<unsigned char> buf(len);
    if (RAND_bytes(buf.data(), static_cast<int>(buf.size())) != 1) {
        uint64_t seed = static_cast<uint64_t>(std::chrono::steady_clock::now().time_since_epoch().count());
        for (size_t i = 0; i < len; ++i) {
            seed = seed * 6364136223846793005ULL + 1442695040888963407ULL;
            buf[i] = static_cast<unsigned char>((seed >> 32) & 0xffu);
        }
    }
    std::string out;
    out.reserve(len);
    for (unsigned char b : buf) {
        out.push_back(kChars[b % kN]);
    }
    return out;
}

std::string to_lower_ascii(std::string s) {
    for (char &c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

bool is_tunnel_iface_sysfs(const std::string &name) {
    auto starts = [&](const char *pfx) { return name.rfind(pfx, 0) == 0; };
    if (starts("tun") || starts("tap") || starts("utun") || starts("wg") ||
        starts("tailscale") || starts("zt") || starts("ppp") || starts("Meta")) {
        // Also verify via sysfs when present
    }
    std::error_code ec;
    fs::path dir = fs::path("/sys/class/net") / name;
    if (fs::exists(dir / "tun_flags", ec)) return true;
    std::string tp = trim_copy(read_first_line((dir / "type").string()));
    if (tp == "65534") return true;
    return starts("tun") || starts("tap") || starts("utun") || starts("wg") ||
           starts("tailscale") || starts("zt") || starts("ppp");
}

bool is_ignored_ipv4(uint32_t host_ip) {
    const uint8_t a = static_cast<uint8_t>((host_ip >> 24) & 0xff);
    const uint8_t b = static_cast<uint8_t>((host_ip >> 16) & 0xff);
    if (a == 127 || a == 0) return true;
    if (a == 169 && b == 254) return true;         // link-local
    if (a == 198 && (b == 18 || b == 19)) return true;  // Clash/benchmark fake-IP
    return false;
}

// ---------- Pure ISO/IEC 18004 QR Code Generator (Versions 1..6, Byte Mode, ECC-L) ----------

struct QrVersionSpec {
    int version;
    int size;
    int data_codewords;
    int blocks;
    int ecc_per_block;
    int align_pos;  // single inner alignment coordinate for V2..V6 (0 for V1)
};

constexpr QrVersionSpec kQrSpecs[] = {
    {1, 21, 19, 1, 7, 0},
    {2, 25, 34, 1, 10, 18},
    {3, 29, 55, 1, 15, 22},
    {4, 33, 80, 1, 20, 26},
    {5, 37, 108, 1, 26, 30},
    {6, 41, 136, 2, 18, 34},
};

uint8_t gf_mul(uint8_t x, uint8_t y) {
    uint8_t r = 0;
    for (int i = 0; i < 8; ++i) {
        if (y & 1) r ^= x;
        bool hi = (x & 0x80) != 0;
        x = static_cast<uint8_t>(x << 1);
        if (hi) x ^= 0x1d;  // 0x11d without x^8
        y >>= 1;
    }
    return r;
}

std::vector<uint8_t> rs_divisor(int degree) {
    std::vector<uint8_t> res(static_cast<size_t>(degree), 0);
    res.back() = 1;
    uint8_t root = 1;
    for (int i = 0; i < degree; ++i) {
        for (size_t j = 0; j < res.size(); ++j) {
            res[j] = gf_mul(res[j], root);
            if (j + 1 < res.size()) res[j] ^= res[j + 1];
        }
        root = gf_mul(root, 0x02);
    }
    return res;
}

std::vector<uint8_t> rs_remainder(const std::vector<uint8_t> &data, const std::vector<uint8_t> &gen) {
    std::vector<uint8_t> rem(gen.size(), 0);
    for (uint8_t b : data) {
        uint8_t factor = static_cast<uint8_t>(b ^ rem[0]);
        std::move(rem.begin() + 1, rem.end(), rem.begin());
        rem.back() = 0;
        for (size_t i = 0; i < gen.size(); ++i) {
            rem[i] ^= gf_mul(gen[i], factor);
        }
    }
    return rem;
}

std::vector<uint8_t> build_qr_codewords(const std::string &text, const QrVersionSpec &spec) {
    std::vector<uint8_t> data;
    data.reserve(static_cast<size_t>(spec.data_codewords));

    uint32_t bitbuf = 0;
    int bitlen = 0;
    auto push_bits = [&](uint32_t val, int n) {
        bitbuf = (bitbuf << n) | (val & ((1u << n) - 1u));
        bitlen += n;
        while (bitlen >= 8) {
            bitlen -= 8;
            data.push_back(static_cast<uint8_t>((bitbuf >> bitlen) & 0xffu));
        }
    };

    push_bits(0b0100, 4);  // Byte mode
    push_bits(static_cast<uint32_t>(text.size()), 8);
    for (unsigned char c : text) push_bits(c, 8);

    const int max_bits = spec.data_codewords * 8;
    const int cur_bits = static_cast<int>(data.size()) * 8 + bitlen;
    const int term_bits = std::min(4, max_bits - cur_bits);
    if (term_bits > 0) push_bits(0, term_bits);
    if (bitlen > 0) push_bits(0, 8 - bitlen);

    bool alt = false;
    while (static_cast<int>(data.size()) < spec.data_codewords) {
        data.push_back(alt ? 0x11 : 0xec);
        alt = !alt;
    }

    const std::vector<uint8_t> gen = rs_divisor(spec.ecc_per_block);
    const int block_data_len = spec.data_codewords / spec.blocks;
    std::vector<std::vector<uint8_t>> dblocks(static_cast<size_t>(spec.blocks));
    std::vector<std::vector<uint8_t>> eblocks(static_cast<size_t>(spec.blocks));
    for (int b = 0; b < spec.blocks; ++b) {
        auto beg = data.begin() + static_cast<std::ptrdiff_t>(b * block_data_len);
        dblocks[static_cast<size_t>(b)].assign(beg, beg + block_data_len);
        eblocks[static_cast<size_t>(b)] = rs_remainder(dblocks[static_cast<size_t>(b)], gen);
    }

    std::vector<uint8_t> all;
    all.reserve(static_cast<size_t>(spec.data_codewords + spec.blocks * spec.ecc_per_block));
    for (int i = 0; i < block_data_len; ++i) {
        for (int b = 0; b < spec.blocks; ++b) {
            all.push_back(dblocks[static_cast<size_t>(b)][static_cast<size_t>(i)]);
        }
    }
    for (int i = 0; i < spec.ecc_per_block; ++i) {
        for (int b = 0; b < spec.blocks; ++b) {
            all.push_back(eblocks[static_cast<size_t>(b)][static_cast<size_t>(i)]);
        }
    }
    return all;
}

uint32_t encode_format_bits_ecc_l(int mask) {
    uint32_t data = static_cast<uint32_t>((1 << 3) | (mask & 7));  // 01 = ECC Level L
    uint32_t rem = data << 10;
    for (int i = 14; i >= 10; --i) {
        if ((rem >> i) & 1u) {
            rem ^= (0x537u << (i - 10));
        }
    }
    return ((data << 10) | rem) ^ 0x5412u;
}

bool mask_bit(int mask, int r, int c) {
    switch (mask) {
        case 0: return ((r + c) % 2) == 0;
        case 1: return (r % 2) == 0;
        case 2: return (c % 3) == 0;
        case 3: return ((r + c) % 3) == 0;
        case 4: return (((r / 2) + (c / 3)) % 2) == 0;
        case 5: return ((r * c) % 2 + (r * c) % 3) == 0;
        case 6: return ((((r * c) % 2) + ((r * c) % 3)) % 2) == 0;
        case 7: return ((((r + c) % 2) + ((r * c) % 3)) % 2) == 0;
        default: return false;
    }
}

int compute_qr_penalty(const std::vector<uint8_t> &m, int sz) {
    int pen = 0;
    auto at = [&](int r, int c) -> bool { return m[static_cast<size_t>(r * sz + c)] != 0; };
    for (int r = 0; r < sz; ++r) {
        int run = 1;
        for (int c = 1; c < sz; ++c) {
            if (at(r, c) == at(r, c - 1)) {
                ++run;
                if (run == 5) pen += 3;
                else if (run > 5) pen += 1;
            } else {
                run = 1;
            }
        }
    }
    for (int c = 0; c < sz; ++c) {
        int run = 1;
        for (int r = 1; r < sz; ++r) {
            if (at(r, c) == at(r - 1, c)) {
                ++run;
                if (run == 5) pen += 3;
                else if (run > 5) pen += 1;
            } else {
                run = 1;
            }
        }
    }
    for (int r = 0; r < sz - 1; ++r) {
        for (int c = 0; c < sz - 1; ++c) {
            bool b = at(r, c);
            if (at(r, c + 1) == b && at(r + 1, c) == b && at(r + 1, c + 1) == b) pen += 3;
        }
    }
    int dark = 0;
    for (uint8_t v : m) dark += v ? 1 : 0;
    int total = sz * sz;
    int diff = std::abs(dark * 20 - total * 10);
    pen += (diff / total) * 10;
    return pen;
}

// ---------- HTTP Helpers ----------

std::string build_http_response(int code,
                                const char *status,
                                const std::string &content_type,
                                const std::string &body,
                                const std::string &extra_headers = "") {
    std::ostringstream oss;
    oss << "HTTP/1.1 " << code << " " << status << "\r\n"
        << "Content-Type: " << content_type << "\r\n"
        << "Content-Length: " << body.size() << "\r\n"
        << "Cache-Control: no-store\r\n"
        << "Connection: close\r\n"
        << extra_headers
        << "\r\n"
        << body;
    return oss.str();
}

bool send_all_fd(int fd, const char *data, size_t len) {
    size_t sent = 0;
    while (sent < len) {
        ssize_t n = ::send(fd, data + sent, len - sent, MSG_NOSIGNAL);
        if (n < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        if (n == 0) return false;
        sent += static_cast<size_t>(n);
    }
    return true;
}

std::string extract_query_param(const std::string &query, const std::string &key) {
    size_t pos = 0;
    while (pos < query.size()) {
        size_t amp = query.find('&', pos);
        std::string part = (amp == std::string::npos) ? query.substr(pos) : query.substr(pos, amp - pos);
        size_t eq = part.find('=');
        if (eq != std::string::npos) {
            if (part.substr(0, eq) == key) {
                return percent_decode(part.substr(eq + 1));
            }
        }
        if (amp == std::string::npos) break;
        pos = amp + 1;
    }
    return "";
}

std::string mobile_portal_html(const std::string &token) {
    // Self-contained responsive mobile portal with photo/video/file upload,
    // PC shared files & image preview/download, and bidirectional text/clipboard transfer.
    std::string html = R"HTML(<!doctype html>
<html lang="zh-CN">
<head>
<meta charset="utf-8" />
<meta name="viewport" content="width=device-width,initial-scale=1,maximum-scale=1,viewport-fit=cover" />
<title>Spinel Drop · 手机快传</title>
<style>
  :root {
    --bg: #f1f5f9; --card: #ffffff; --fg: #0f172a; --muted: #64748b;
    --border: rgba(15, 23, 42, 0.10); --accent: #0284c7; --accent-soft: rgba(2, 132, 199, 0.12);
    --green: #059669;
  }
  @media (prefers-color-scheme: dark) {
    :root {
      --bg: #0b1220; --card: #131d31; --fg: #f1f5f9; --muted: #94a3b8;
      --border: rgba(148, 163, 184, 0.16); --accent: #38bdf8; --accent-soft: rgba(56, 189, 248, 0.16);
      --green: #34d399;
    }
  }
  * { box-sizing: border-box; -webkit-tap-highlight-color: transparent; }
  body { margin: 0; font-family: -apple-system, BlinkMacSystemFont, "Segoe UI", "PingFang SC", "Noto Sans CJK SC", sans-serif; background: var(--bg); color: var(--fg); padding: 14px 14px 36px; }
  .wrap { max-width: 560px; margin: 0 auto; display: flex; flex-direction: column; gap: 12px; }
  .hdr { display: flex; align-items: center; justify-content: space-between; padding: 4px 2px; }
  .hdr h1 { margin: 0; font-size: 19px; font-weight: 700; }
  .badge { font-size: 12px; padding: 3px 9px; border-radius: 999px; background: var(--accent-soft); color: var(--accent); font-weight: 600; }
  .card { background: var(--card); border: 1px solid var(--border); border-radius: 14px; padding: 14px; display: flex; flex-direction: column; gap: 10px; }
  .card-title { font-size: 14px; font-weight: 700; display: flex; align-items: center; justify-content: space-between; }
  .muted { font-size: 12px; color: var(--muted); }
  .actions { display: grid; grid-template-columns: 1fr 1fr; gap: 9px; }
  .btn { appearance: none; border: 1px solid var(--border); background: var(--card); color: var(--fg); border-radius: 10px; padding: 11px 12px; font-size: 14px; font-weight: 600; cursor: pointer; text-align: center; text-decoration: none; display: inline-flex; align-items: center; justify-content: center; gap: 6px; }
  .btn.primary { background: var(--accent); color: #ffffff; border-color: transparent; }
  .btn.small { padding: 6px 10px; font-size: 12.5px; border-radius: 8px; }
  .btn:active { opacity: 0.82; }
  .list { display: flex; flex-direction: column; gap: 8px; }
  .item { display: flex; align-items: center; justify-content: space-between; gap: 10px; padding: 9px 10px; border-radius: 10px; border: 1px solid var(--border); }
  .item-left { display: flex; align-items: center; gap: 10px; min-width: 0; flex: 1; }
  .thumb { width: 42px; height: 42px; border-radius: 8px; object-fit: cover; background: var(--accent-soft); flex-shrink: 0; }
  .meta { min-width: 0; flex: 1; }
  .name { font-size: 13.5px; font-weight: 600; white-space: nowrap; overflow: hidden; text-overflow: ellipsis; }
  .sub { font-size: 11.5px; color: var(--muted); margin-top: 2px; }
  .prog-track { width: 100%; height: 6px; border-radius: 999px; background: var(--border); overflow: hidden; margin-top: 6px; }
  .prog-fill { height: 100%; width: 0%; background: var(--accent); transition: width 0.12s linear; }
  .composer { display: flex; gap: 8px; }
  textarea { flex: 1; min-height: 44px; max-height: 120px; border-radius: 10px; border: 1px solid var(--border); background: transparent; color: var(--fg); padding: 9px 10px; font-size: 14px; font-family: inherit; resize: vertical; }
  .msg-row { padding: 9px 10px; border-radius: 10px; border: 1px solid var(--border); display: flex; align-items: flex-start; justify-content: space-between; gap: 10px; }
  .msg-body { font-size: 13.5px; line-height: 1.45; white-space: pre-wrap; word-break: break-word; flex: 1; }
  .toast { position: fixed; left: 50%; bottom: 18px; transform: translateX(-50%); background: rgba(15, 23, 42, 0.88); color: #fff; padding: 8px 14px; border-radius: 999px; font-size: 13px; display: none; z-index: 99; }
</style>
</head>
<body>
<div class="wrap">
  <div class="hdr">
    <h1>手机快传 · Spinel OS</h1>
    <span class="badge" id="conn-badge">局域网直连</span>
  </div>

  <section class="card">
    <div class="card-title"><span>发送图片 / 文件到电脑</span><span class="muted">原图原文件直传</span></div>
    <div class="actions">
      <button type="button" class="btn primary" id="btn-pick-media">选择相册照片 / 视频</button>
      <button type="button" class="btn" id="btn-pick-files">选择手机文件</button>
    </div>
    <input type="file" id="inp-media" accept="image/*,video/*" multiple hidden />
    <input type="file" id="inp-files" multiple hidden />
    <div class="list" id="upload-queue"></div>
  </section>

  <section class="card">
    <div class="card-title"><span>电脑发来的文件</span><span class="muted" id="shared-count">0 项</span></div>
    <div class="list" id="shared-list"><div class="muted">电脑端拖入文件或从文件管理右键「发送到手机」后将在此显示</div></div>
  </section>

  <section class="card">
    <div class="card-title"><span>双向文字 / 链接互传</span><span class="muted">支持一键复制</span></div>
    <div class="composer">
      <textarea id="txt-input" placeholder="输入文字或粘贴网址发送到电脑..."></textarea>
      <button type="button" class="btn primary small" id="btn-send-txt" style="min-width:64px;">发送</button>
    </div>
    <div class="list" id="msg-list"></div>
  </section>

  <section class="card">
    <div class="card-title"><span>已上传到电脑的文件</span><span class="muted" id="recv-count">0 项</span></div>
    <div class="list" id="recv-list"><div class="muted">暂无上传记录</div></div>
  </section>
</div>
<div class="toast" id="toast"></div>
<script>
(() => {
  const TOKEN = "__TOKEN__";
  const toastEl = document.getElementById("toast");
  let toastTimer = 0;
  function showToast(msg) {
    toastEl.textContent = msg;
    toastEl.style.display = "block";
    clearTimeout(toastTimer);
    toastTimer = setTimeout(() => { toastEl.style.display = "none"; }, 2200);
  }
  function fmtBytes(b) {
    b = Number(b) || 0;
    if (b < 1024) return b + " B";
    if (b < 1048576) return (b / 1024).toFixed(1) + " KB";
    if (b < 1073741824) return (b / 1048576).toFixed(1) + " MB";
    return (b / 1073741824).toFixed(2) + " GB";
  }
  function copyTextSafe(text) {
    if (navigator.clipboard && window.isSecureContext) {
      navigator.clipboard.writeText(text).then(() => showToast("已复制")).catch(() => fallbackCopy(text));
    } else {
      fallbackCopy(text);
    }
  }
  function fallbackCopy(text) {
    const ta = document.createElement("textarea");
    ta.value = text;
    ta.style.position = "fixed";
    ta.style.left = "-9999px";
    document.body.appendChild(ta);
    ta.focus();
    ta.select();
    try {
      document.execCommand("copy");
      showToast("已复制到手机剪贴板");
    } catch {
      showToast("请长按文本手动复制");
    }
    document.body.removeChild(ta);
  }

  const queueEl = document.getElementById("upload-queue");
  function uploadFiles(fileList) {
    const files = Array.from(fileList || []);
    if (!files.length) return;
    files.forEach((file) => {
      const row = document.createElement("div");
      row.className = "item";
      const box = document.createElement("div");
      box.className = "meta";
      const nm = document.createElement("div");
      nm.className = "name";
      nm.textContent = file.name;
      const sub = document.createElement("div");
      sub.className = "sub";
      sub.textContent = "等待上传 · " + fmtBytes(file.size);
      const track = document.createElement("div");
      track.className = "prog-track";
      const fill = document.createElement("div");
      fill.className = "prog-fill";
      track.appendChild(fill);
      box.append(nm, sub, track);
      row.appendChild(box);
      queueEl.prepend(row);

      const xhr = new XMLHttpRequest();
      xhr.open("POST", "/api/upload?t=" + encodeURIComponent(TOKEN) + "&name=" + encodeURIComponent(file.name), true);
      xhr.upload.onprogress = (ev) => {
        if (ev.lengthComputable && ev.total > 0) {
          const pct = Math.min(100, Math.round((ev.loaded / ev.total) * 100));
          fill.style.width = pct + "%";
          sub.textContent = `上传中 ${pct}% · ${fmtBytes(ev.loaded)} / ${fmtBytes(ev.total)}`;
        }
      };
      xhr.onload = () => {
        if (xhr.status >= 200 && xhr.status < 300) {
          fill.style.width = "100%";
          fill.style.background = "var(--green)";
          sub.textContent = "已保存到电脑 · " + fmtBytes(file.size);
          refreshState();
        } else {
          fill.style.background = "#ef4444";
          sub.textContent = "上传失败 (HTTP " + xhr.status + ")";
        }
      };
      xhr.onerror = () => {
        fill.style.background = "#ef4444";
        sub.textContent = "网络中断，上传失败";
      };
      xhr.send(file);
    });
  }

  document.getElementById("btn-pick-media").addEventListener("click", () => {
    const el = document.getElementById("inp-media");
    el.value = "";
    el.click();
  });
  document.getElementById("btn-pick-files").addEventListener("click", () => {
    const el = document.getElementById("inp-files");
    el.value = "";
    el.click();
  });
  document.getElementById("inp-media").addEventListener("change", (e) => uploadFiles(e.target.files));
  document.getElementById("inp-files").addEventListener("change", (e) => uploadFiles(e.target.files));

  async function sendText() {
    const ta = document.getElementById("txt-input");
    const txt = (ta.value || "").trim();
    if (!txt) return;
    const res = await fetch("/api/text?t=" + encodeURIComponent(TOKEN), {
      method: "POST",
      headers: { "Content-Type": "text/plain; charset=utf-8" },
      body: txt
    });
    if (res.ok) {
      ta.value = "";
      showToast("已发送到电脑");
      refreshState();
    } else {
      showToast("发送失败");
    }
  }
  document.getElementById("btn-send-txt").addEventListener("click", sendText);

  let lastSig = "";
  async function refreshState() {
    try {
      const res = await fetch("/api/files?t=" + encodeURIComponent(TOKEN), { cache: "no-store" });
      if (!res.ok) return;
      const data = await res.json();
      const sig = JSON.stringify(data);
      if (sig === lastSig) return;
      lastSig = sig;

      const shared = Array.isArray(data.shared) ? data.shared : [];
      document.getElementById("shared-count").textContent = shared.length + " 项";
      const sList = document.getElementById("shared-list");
      sList.innerHTML = "";
      if (!shared.length) {
        const em = document.createElement("div");
        em.className = "muted";
        em.textContent = "电脑端拖入文件或右键「发送到手机」后将在此显示";
        sList.appendChild(em);
      } else {
        shared.forEach((f) => {
          const row = document.createElement("div");
          row.className = "item";
          const left = document.createElement("div");
          left.className = "item-left";
          if (f.is_image) {
            const img = document.createElement("img");
            img.className = "thumb";
            img.alt = f.name;
            img.src = "/api/download/" + encodeURIComponent(f.id) + "?t=" + encodeURIComponent(TOKEN) + "&preview=1";
            left.appendChild(img);
          }
          const meta = document.createElement("div");
          meta.className = "meta";
          const nm = document.createElement("div");
          nm.className = "name";
          nm.textContent = f.name;
          const sub = document.createElement("div");
          sub.className = "sub";
          sub.textContent = fmtBytes(f.size);
          meta.append(nm, sub);
          left.appendChild(meta);

          const dl = document.createElement("a");
          dl.className = "btn primary small";
          dl.textContent = "下载";
          dl.href = "/api/download/" + encodeURIComponent(f.id) + "?t=" + encodeURIComponent(TOKEN);
          dl.setAttribute("download", f.name);
          row.append(left, dl);
          sList.appendChild(row);
        });
      }

      const msgs = Array.isArray(data.messages) ? data.messages : [];
      const mList = document.getElementById("msg-list");
      mList.innerHTML = "";
      msgs.slice().reverse().forEach((m) => {
        const row = document.createElement("div");
        row.className = "msg-row";
        const body = document.createElement("div");
        body.className = "msg-body";
        body.textContent = (m.sender === "pc" ? "[电脑] " : "[手机] ") + m.text;
        const cp = document.createElement("button");
        cp.type = "button";
        cp.className = "btn small";
        cp.textContent = "复制";
        cp.addEventListener("click", () => copyTextSafe(m.text));
        row.append(body, cp);
        mList.appendChild(row);
      });

      const recv = Array.isArray(data.received) ? data.received : [];
      document.getElementById("recv-count").textContent = recv.length + " 项";
      const rList = document.getElementById("recv-list");
      rList.innerHTML = "";
      if (!recv.length) {
        const em = document.createElement("div");
        em.className = "muted";
        em.textContent = "暂无上传记录";
        rList.appendChild(em);
      } else {
        recv.slice().reverse().forEach((f) => {
          const row = document.createElement("div");
          row.className = "item";
          const meta = document.createElement("div");
          meta.className = "meta";
          const nm = document.createElement("div");
          nm.className = "name";
          nm.textContent = f.name;
          const sub = document.createElement("div");
          sub.className = "sub";
          sub.textContent = fmtBytes(f.size) + " · 已保存到电脑";
          meta.append(nm, sub);
          row.appendChild(meta);
          rList.appendChild(row);
        });
      }
    } catch {}
  }

  refreshState();
  setInterval(refreshState, 1500);
})();
</script>
</body>
</html>
)HTML";
    size_t pos = html.find("__TOKEN__");
    if (pos != std::string::npos) html.replace(pos, 9, token);
    return html;
}

}  // namespace

std::string sanitize_drop_filename(const std::string &raw) {
    std::string s = raw;
    // Strip path components both POSIX and Windows style
    size_t slash = s.find_last_of("/\\");
    if (slash != std::string::npos) s = s.substr(slash + 1);

    std::string clean;
    clean.reserve(s.size());
    for (unsigned char ch : s) {
        if (ch < 0x20 || ch == 0x7f || ch == '/' || ch == '\\' ||
            ch == ':' || ch == '*' || ch == '?' || ch == '"' ||
            ch == '<' || ch == '>' || ch == '|') {
            clean.push_back('_');
        } else {
            clean.push_back(static_cast<char>(ch));
        }
    }
    clean = trim_copy(clean);
    while (!clean.empty() && clean.front() == '.') clean.erase(clean.begin());
    if (clean.empty() || clean == "." || clean == "..") {
        return "phone_file";
    }
    return clean;
}

fs::path resolve_unique_drop_path(const fs::path &dir, const std::string &sanitized_name) {
    std::string base_name = sanitize_drop_filename(sanitized_name);
    fs::path candidate = dir / base_name;
    std::error_code ec;
    if (!fs::exists(candidate, ec)) return candidate;

    fs::path p(base_name);
    std::string stem = p.stem().string();
    std::string ext = p.extension().string();
    if (stem.empty()) {
        stem = base_name;
        ext.clear();
    }
    for (int i = 1; i < 10000; ++i) {
        fs::path next = dir / (stem + " (" + std::to_string(i) + ")" + ext);
        if (!fs::exists(next, ec)) return next;
    }
    return dir / (stem + "_" + random_token(4) + ext);
}

std::string guess_mime_type(const std::string &filename, bool *is_image) {
    std::string ext = to_lower_ascii(fs::path(filename).extension().string());
    if (is_image) *is_image = false;
    if (ext == ".jpg" || ext == ".jpeg") { if (is_image) *is_image = true; return "image/jpeg"; }
    if (ext == ".png") { if (is_image) *is_image = true; return "image/png"; }
    if (ext == ".webp") { if (is_image) *is_image = true; return "image/webp"; }
    if (ext == ".gif") { if (is_image) *is_image = true; return "image/gif"; }
    if (ext == ".bmp") { if (is_image) *is_image = true; return "image/bmp"; }
    if (ext == ".heic" || ext == ".heif") { if (is_image) *is_image = true; return "image/heic"; }
    if (ext == ".svg") { if (is_image) *is_image = true; return "image/svg+xml"; }
    if (ext == ".mp4" || ext == ".m4v") return "video/mp4";
    if (ext == ".mov") return "video/quicktime";
    if (ext == ".mkv") return "video/x-matroska";
    if (ext == ".webm") return "video/webm";
    if (ext == ".mp3") return "audio/mpeg";
    if (ext == ".m4a") return "audio/mp4";
    if (ext == ".flac") return "audio/flac";
    if (ext == ".wav") return "audio/wav";
    if (ext == ".pdf") return "application/pdf";
    if (ext == ".txt" || ext == ".log" || ext == ".md") return "text/plain; charset=utf-8";
    if (ext == ".json") return "application/json; charset=utf-8";
    if (ext == ".zip") return "application/zip";
    return "application/octet-stream";
}

std::string percent_decode(const std::string &in) {
    std::string out;
    out.reserve(in.size());
    for (size_t i = 0; i < in.size(); ++i) {
        if (in[i] == '%' && i + 2 < in.size() &&
            std::isxdigit(static_cast<unsigned char>(in[i + 1])) &&
            std::isxdigit(static_cast<unsigned char>(in[i + 2]))) {
            unsigned int val = 0;
            std::sscanf(in.substr(i + 1, 2).c_str(), "%x", &val);
            out.push_back(static_cast<char>(val));
            i += 2;
        } else if (in[i] == '+') {
            out.push_back(' ');
        } else {
            out.push_back(in[i]);
        }
    }
    return out;
}

std::string percent_encode(const std::string &in) {
    static constexpr char kHex[] = "0123456789ABCDEF";
    std::string out;
    out.reserve(in.size());
    for (unsigned char c : in) {
        if (std::isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~') {
            out.push_back(static_cast<char>(c));
        } else {
            out.push_back('%');
            out.push_back(kHex[(c >> 4) & 0x0f]);
            out.push_back(kHex[c & 0x0f]);
        }
    }
    return out;
}

std::vector<LanAddress> detect_lan_ipv4_addresses() {
    std::vector<LanAddress> out;
    struct ifaddrs *ifap = nullptr;
    if (::getifaddrs(&ifap) != 0 || !ifap) return out;

    std::error_code ec;
    for (struct ifaddrs *ifa = ifap; ifa != nullptr; ifa = ifa->ifa_next) {
        if (!ifa->ifa_addr || ifa->ifa_addr->sa_family != AF_INET) continue;
        if (!(ifa->ifa_flags & IFF_UP) || (ifa->ifa_flags & IFF_LOOPBACK)) continue;

        std::string name = ifa->ifa_name ? ifa->ifa_name : "";
        if (spinel::net_traffic::is_ignored_interface_name(name) || is_tunnel_iface_sysfs(name)) {
            continue;
        }

        const auto *sa = reinterpret_cast<const struct sockaddr_in *>(ifa->ifa_addr);
        uint32_t host_ip = ntohl(sa->sin_addr.s_addr);
        if (is_ignored_ipv4(host_ip)) continue;

        char ip_buf[INET_ADDRSTRLEN]{};
        if (!::inet_ntop(AF_INET, &sa->sin_addr, ip_buf, sizeof(ip_buf))) continue;

        fs::path sys_dir = fs::path("/sys/class/net") / name;
        bool physical = fs::exists(sys_dir / "device", ec);
        std::string kind = "virtual";
        if (physical) {
            kind = (fs::exists(sys_dir / "wireless", ec) || fs::exists(sys_dir / "phy80211", ec))
                       ? "wifi"
                       : "ethernet";
        }
        out.push_back({name, ip_buf, kind, physical});
    }
    ::freeifaddrs(ifap);

    std::sort(out.begin(), out.end(), [](const LanAddress &a, const LanAddress &b) {
        if (a.is_physical != b.is_physical) return a.is_physical > b.is_physical;
        if (a.kind != b.kind) {
            if (a.kind == "wifi" || a.kind == "ethernet") return true;
        }
        return a.iface < b.iface;
    });
    return out;
}

std::string generate_qr_svg(const std::string &text) {
    if (text.empty()) return "";
    const QrVersionSpec *spec = nullptr;
    for (const auto &cand : kQrSpecs) {
        if (static_cast<int>(text.size()) <= cand.data_codewords - 2) {
            spec = &cand;
            break;
        }
    }
    if (!spec) return "";

    const int sz = spec->size;
    std::vector<uint8_t> modules(static_cast<size_t>(sz * sz), 0);
    std::vector<uint8_t> is_func(static_cast<size_t>(sz * sz), 0);

    auto set_func = [&](int r, int c, bool dark) {
        if (r < 0 || r >= sz || c < 0 || c >= sz) return;
        modules[static_cast<size_t>(r * sz + c)] = dark ? 1 : 0;
        is_func[static_cast<size_t>(r * sz + c)] = 1;
    };

    auto draw_finder = [&](int top, int left) {
        for (int dr = -1; dr <= 7; ++dr) {
            for (int dc = -1; dc <= 7; ++dc) {
                int rr = top + dr;
                int cc = left + dc;
                if (rr < 0 || rr >= sz || cc < 0 || cc >= sz) continue;
                int dist = std::max(std::abs(dr - 3), std::abs(dc - 3));
                bool dark = (dr >= 0 && dr <= 6 && dc >= 0 && dc <= 6) && (dist != 2);
                set_func(rr, cc, dark);
            }
        }
    };

    draw_finder(0, 0);
    draw_finder(0, sz - 7);
    draw_finder(sz - 7, 0);

    if (spec->align_pos > 0) {
        const int cr = spec->align_pos;
        const int cc = spec->align_pos;
        for (int dr = -2; dr <= 2; ++dr) {
            for (int dc = -2; dc <= 2; ++dc) {
                int dist = std::max(std::abs(dr), std::abs(dc));
                set_func(cr + dr, cc + dc, dist != 1);
            }
        }
    }

    for (int i = 8; i < sz - 8; ++i) {
        bool dark = (i % 2) == 0;
        if (!is_func[static_cast<size_t>(6 * sz + i)]) set_func(6, i, dark);
        if (!is_func[static_cast<size_t>(i * sz + 6)]) set_func(i, 6, dark);
    }

    // Reserve format info + dark module
    for (int i = 0; i <= 8; ++i) {
        if (i != 6) {
            is_func[static_cast<size_t>(8 * sz + i)] = 1;
            is_func[static_cast<size_t>(i * sz + 8)] = 1;
        }
    }
    for (int i = sz - 8; i < sz; ++i) {
        is_func[static_cast<size_t>(8 * sz + i)] = 1;
        is_func[static_cast<size_t>(i * sz + 8)] = 1;
    }
    set_func(sz - 8, 8, true);

    const std::vector<uint8_t> codewords = build_qr_codewords(text, *spec);
    size_t bit_idx = 0;
    const size_t total_bits = codewords.size() * 8;
    bool upward = true;
    for (int right = sz - 1; right >= 1; right -= 2) {
        if (right == 6) right = 5;
        for (int step = 0; step < sz; ++step) {
            int r = upward ? (sz - 1 - step) : step;
            for (int side = 0; side < 2; ++side) {
                int c = right - side;
                if (is_func[static_cast<size_t>(r * sz + c)]) continue;
                bool bit = false;
                if (bit_idx < total_bits) {
                    bit = ((codewords[bit_idx >> 3] >> (7 - (bit_idx & 7))) & 1u) != 0;
                    ++bit_idx;
                }
                modules[static_cast<size_t>(r * sz + c)] = bit ? 1 : 0;
            }
        }
        upward = !upward;
    }

    int best_mask = 0;
    int best_pen = 1 << 30;
    std::vector<uint8_t> best_grid;

    for (int mask = 0; mask < 8; ++mask) {
        std::vector<uint8_t> grid = modules;
        for (int r = 0; r < sz; ++r) {
            for (int c = 0; c < sz; ++c) {
                if (!is_func[static_cast<size_t>(r * sz + c)] && mask_bit(mask, r, c)) {
                    grid[static_cast<size_t>(r * sz + c)] ^= 1u;
                }
            }
        }
        const uint32_t fmt = encode_format_bits_ecc_l(mask);
        for (int i = 0; i <= 5; ++i) {
            grid[static_cast<size_t>(8 * sz + i)] = static_cast<uint8_t>((fmt >> (14 - i)) & 1u);
            grid[static_cast<size_t>(i * sz + 8)] = static_cast<uint8_t>((fmt >> i) & 1u);
        }
        grid[static_cast<size_t>(8 * sz + 7)] = static_cast<uint8_t>((fmt >> 8) & 1u);
        grid[static_cast<size_t>(8 * sz + 8)] = static_cast<uint8_t>((fmt >> 7) & 1u);
        grid[static_cast<size_t>(7 * sz + 8)] = static_cast<uint8_t>((fmt >> 6) & 1u);
        for (int i = 0; i < 7; ++i) {
            grid[static_cast<size_t>((sz - 1 - i) * sz + 8)] = static_cast<uint8_t>((fmt >> (14 - i)) & 1u);
        }
        for (int i = 0; i < 8; ++i) {
            grid[static_cast<size_t>(8 * sz + (sz - 8 + i))] = static_cast<uint8_t>((fmt >> (7 - i)) & 1u);
        }

        int pen = compute_qr_penalty(grid, sz);
        if (pen < best_pen) {
            best_pen = pen;
            best_mask = mask;
            best_grid = std::move(grid);
        }
    }
    (void)best_mask;

    constexpr int kQuiet = 2;
    const int vb = sz + kQuiet * 2;
    std::ostringstream svg;
    svg << "<svg xmlns=\"http://www.w3.org/2000/svg\" viewBox=\"0 0 " << vb << " " << vb
        << "\" shape-rendering=\"crispEdges\">"
        << "<rect width=\"" << vb << "\" height=\"" << vb << "\" fill=\"#ffffff\"/>"
        << "<path fill=\"#0f172a\" d=\"";
    for (int r = 0; r < sz; ++r) {
        for (int c = 0; c < sz; ++c) {
            if (best_grid[static_cast<size_t>(r * sz + c)]) {
                svg << "M" << (c + kQuiet) << "," << (r + kQuiet) << "h1v1h-1z";
            }
        }
    }
    svg << "\"/></svg>";
    return svg.str();
}

PhoneDropServer::PhoneDropServer() {
    token_ = random_token(8);
    save_dir_ = (fs::path(home_dir()) / "Downloads/SpinelDrop").string();
}

PhoneDropServer::~PhoneDropServer() {
    stop();
}

std::string PhoneDropServer::current_token_locked() const {
    return token_;
}

bool PhoneDropServer::validate_token_locked(const std::string &tok) const {
    return !token_.empty() && tok == token_;
}

void PhoneDropServer::refresh_lan_locked() {
    lan_ips_ = detect_lan_ipv4_addresses();
    bool still_valid = false;
    for (const auto &a : lan_ips_) {
        if (a.ip == selected_ip_) {
            still_valid = true;
            break;
        }
    }
    if (!still_valid) {
        selected_ip_ = lan_ips_.empty() ? "127.0.0.1" : lan_ips_.front().ip;
    }
}

bool PhoneDropServer::start(uint16_t preferred_port) {
    if (running_.load()) return true;

    auto try_bind = [](uint16_t p, uint16_t &bound_port) -> int {
        int fd = ::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
        if (fd < 0) return -1;
        int yes = 1;
        ::setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes));

        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = htonl(INADDR_ANY);
        addr.sin_port = htons(p);
        if (::bind(fd, reinterpret_cast<sockaddr *>(&addr), sizeof(addr)) != 0 ||
            ::listen(fd, 32) != 0) {
            ::close(fd);
            return -1;
        }
        socklen_t alen = sizeof(addr);
        if (::getsockname(fd, reinterpret_cast<sockaddr *>(&addr), &alen) != 0) {
            ::close(fd);
            return -1;
        }
        bound_port = ntohs(addr.sin_port);
        return fd;
    };

    int lfd = -1;
    uint16_t bound_port = 0;
    if (preferred_port > 0) {
        lfd = try_bind(preferred_port, bound_port);
    } else {
        for (uint16_t p = 53318; p <= 53330; ++p) {
            lfd = try_bind(p, bound_port);
            if (lfd >= 0) break;
        }
        if (lfd < 0) lfd = try_bind(0, bound_port);
    }

    if (lfd < 0) {
        std::lock_guard<std::mutex> lock(mu_);
        last_error_ = "无法监听局域网端口，请检查端口占用或系统权限。";
        return false;
    }

    {
        std::lock_guard<std::mutex> lock(mu_);
        listen_fd_ = lfd;
        port_ = bound_port;
        if (token_.empty()) token_ = random_token(8);
        last_error_.clear();
        refresh_lan_locked();
        std::error_code ec;
        fs::create_directories(save_dir_, ec);
    }

    running_.store(true);
    accept_thread_ = std::thread(&PhoneDropServer::accept_loop, this);
    return true;
}

void PhoneDropServer::stop() {
    running_.store(false);
    int fd_to_close = -1;
    {
        std::lock_guard<std::mutex> lock(mu_);
        fd_to_close = listen_fd_;
        listen_fd_ = -1;
        port_ = 0;
    }
    if (fd_to_close >= 0) {
        ::shutdown(fd_to_close, SHUT_RDWR);
        ::close(fd_to_close);
    }
    {
        std::lock_guard<std::mutex> clk(clients_mu_);
        for (int cfd : active_client_fds_) {
            ::shutdown(cfd, SHUT_RDWR);
        }
    }
    if (accept_thread_.joinable()) {
        accept_thread_.join();
    }
    for (int i = 0; i < 240 && active_workers_.load() > 0; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(25));
    }
}

void PhoneDropServer::regenerate_token() {
    std::lock_guard<std::mutex> lock(mu_);
    token_ = random_token(8);
}

void PhoneDropServer::set_selected_ip(const std::string &ip) {
    std::lock_guard<std::mutex> lock(mu_);
    refresh_lan_locked();
    for (const auto &a : lan_ips_) {
        if (a.ip == ip) {
            selected_ip_ = ip;
            return;
        }
    }
}

void PhoneDropServer::set_save_dir(const std::string &dir) {
    std::string trimmed = trim_copy(dir);
    if (trimmed.empty()) return;
    std::error_code ec;
    fs::create_directories(trimmed, ec);
    if (!fs::is_directory(trimmed, ec)) return;
    std::lock_guard<std::mutex> lock(mu_);
    save_dir_ = trimmed;
}

bool PhoneDropServer::add_shared_file(const std::string &path) {
    std::error_code ec;
    fs::path p(path);
    if (!fs::exists(p, ec) || !fs::is_regular_file(p, ec)) return false;
    fs::path canon = fs::weakly_canonical(p, ec);
    std::string norm_path = canon.empty() ? p.string() : canon.string();
    uint64_t fsize = static_cast<uint64_t>(fs::file_size(p, ec));
    std::string fname = p.filename().string();
    bool is_img = false;
    std::string mime = guess_mime_type(fname, &is_img);

    std::lock_guard<std::mutex> lock(mu_);
    for (const auto &sf : shared_files_) {
        if (sf.path == norm_path) return true;
    }
    SharedFile item;
    item.id = "s" + std::to_string(next_seq_++);
    item.path = norm_path;
    item.name = fname;
    item.size = fsize;
    item.mime = mime;
    item.is_image = is_img;
    shared_files_.push_back(std::move(item));
    return true;
}

void PhoneDropServer::remove_shared_file(const std::string &id) {
    std::lock_guard<std::mutex> lock(mu_);
    shared_files_.erase(
        std::remove_if(shared_files_.begin(), shared_files_.end(),
                       [&](const SharedFile &f) { return f.id == id; }),
        shared_files_.end());
}

void PhoneDropServer::clear_shared_files() {
    std::lock_guard<std::mutex> lock(mu_);
    shared_files_.clear();
}

void PhoneDropServer::add_pc_text(const std::string &text) {
    std::string clean = trim_copy(text);
    if (clean.empty()) return;
    std::lock_guard<std::mutex> lock(mu_);
    DropMessage m;
    m.id = "m" + std::to_string(next_seq_++);
    m.sender = "pc";
    m.text = std::move(clean);
    m.ts = static_cast<int64_t>(std::time(nullptr));
    messages_.push_back(std::move(m));
    if (messages_.size() > 50) {
        messages_.erase(messages_.begin(), messages_.begin() + static_cast<std::ptrdiff_t>(messages_.size() - 50));
    }
}

std::string PhoneDropServer::get_message_text(const std::string &id) const {
    std::lock_guard<std::mutex> lock(mu_);
    for (const auto &m : messages_) {
        if (m.id == id) return m.text;
    }
    return "";
}

void PhoneDropServer::set_on_file_received(std::function<void(const ReceivedFile &)> cb) {
    std::lock_guard<std::mutex> lock(mu_);
    on_file_received_ = std::move(cb);
}

DropSnapshot PhoneDropServer::snapshot() const {
    std::lock_guard<std::mutex> lock(mu_);
    DropSnapshot snap;
    snap.running = running_.load();
    snap.port = port_;
    snap.token = token_;
    snap.save_dir = save_dir_;
    snap.last_error = last_error_;

    const_cast<PhoneDropServer *>(this)->refresh_lan_locked();
    snap.selected_ip = selected_ip_;
    snap.lan_ips = lan_ips_;
    if (snap.running && snap.port > 0 && !snap.selected_ip.empty()) {
        snap.url = "http://" + snap.selected_ip + ":" + std::to_string(snap.port) + "/?t=" + snap.token;
        snap.qr_svg = generate_qr_svg(snap.url);
    }
    snap.shared_files = shared_files_;
    snap.received_files = received_files_;
    snap.active_uploads = active_uploads_;
    snap.messages = messages_;
    return snap;
}

std::string PhoneDropServer::snapshot_json() const {
    DropSnapshot s = snapshot();
    std::ostringstream js;
    js << "{"
       << "\"running\":" << (s.running ? "true" : "false") << ","
       << "\"port\":" << s.port << ","
       << "\"token\":\"" << json_escape(s.token) << "\","
       << "\"selected_ip\":\"" << json_escape(s.selected_ip) << "\","
       << "\"url\":\"" << json_escape(s.url) << "\","
       << "\"qr_svg\":\"" << json_escape(s.qr_svg) << "\","
       << "\"save_dir\":\"" << json_escape(s.save_dir) << "\","
       << "\"last_error\":\"" << json_escape(s.last_error) << "\","
       << "\"lan_ips\":[";
    for (size_t i = 0; i < s.lan_ips.size(); ++i) {
        if (i > 0) js << ",";
        const auto &a = s.lan_ips[i];
        js << "{\"iface\":\"" << json_escape(a.iface) << "\","
           << "\"ip\":\"" << json_escape(a.ip) << "\","
           << "\"kind\":\"" << json_escape(a.kind) << "\","
           << "\"is_physical\":" << (a.is_physical ? "true" : "false") << "}";
    }
    js << "],\"shared_files\":[";
    for (size_t i = 0; i < s.shared_files.size(); ++i) {
        if (i > 0) js << ",";
        const auto &f = s.shared_files[i];
        js << "{\"id\":\"" << json_escape(f.id) << "\","
           << "\"name\":\"" << json_escape(f.name) << "\","
           << "\"size\":" << f.size << ","
           << "\"mime\":\"" << json_escape(f.mime) << "\","
           << "\"is_image\":" << (f.is_image ? "true" : "false") << "}";
    }
    js << "],\"received_files\":[";
    for (size_t i = 0; i < s.received_files.size(); ++i) {
        if (i > 0) js << ",";
        const auto &f = s.received_files[i];
        js << "{\"id\":\"" << json_escape(f.id) << "\","
           << "\"name\":\"" << json_escape(f.name) << "\","
           << "\"path\":\"" << json_escape(f.path) << "\","
           << "\"size\":" << f.size << ","
           << "\"received_at\":" << f.received_at << ","
           << "\"is_image\":" << (f.is_image ? "true" : "false") << "}";
    }
    js << "],\"active_uploads\":[";
    for (size_t i = 0; i < s.active_uploads.size(); ++i) {
        if (i > 0) js << ",";
        const auto &u = s.active_uploads[i];
        js << "{\"id\":\"" << json_escape(u.id) << "\","
           << "\"name\":\"" << json_escape(u.name) << "\","
           << "\"received_bytes\":" << u.received_bytes << ","
           << "\"total_bytes\":" << u.total_bytes << "}";
    }
    js << "],\"messages\":[";
    for (size_t i = 0; i < s.messages.size(); ++i) {
        if (i > 0) js << ",";
        const auto &m = s.messages[i];
        js << "{\"id\":\"" << json_escape(m.id) << "\","
           << "\"sender\":\"" << json_escape(m.sender) << "\","
           << "\"text\":\"" << json_escape(m.text) << "\","
           << "\"ts\":" << m.ts << "}";
    }
    js << "]}";
    return js.str();
}

void PhoneDropServer::accept_loop() {
    while (running_.load()) {
        int lfd = -1;
        {
            std::lock_guard<std::mutex> lock(mu_);
            lfd = listen_fd_;
        }
        if (lfd < 0) break;

        pollfd pfd{lfd, POLLIN, 0};
        int prc = ::poll(&pfd, 1, 150);
        if (prc < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (prc == 0) continue;

        int cfd = ::accept4(lfd, nullptr, nullptr, SOCK_CLOEXEC);
        if (cfd < 0) {
            if (errno == EINTR || errno == EAGAIN) continue;
            if (!running_.load()) break;
            continue;
        }

        constexpr int kMaxConcurrentWorkers = 16;
        if (active_workers_.load() >= kMaxConcurrentWorkers) {
            std::string busy_resp = build_http_response(
                503, "Service Unavailable", "application/json", "{\"ok\":false,\"error\":\"busy\"}");
            send_all_fd(cfd, busy_resp.data(), busy_resp.size());
            ::close(cfd);
            continue;
        }

        active_workers_.fetch_add(1);
        {
            std::lock_guard<std::mutex> clk(clients_mu_);
            active_client_fds_.insert(cfd);
        }
        try {
            std::thread([this, cfd]() {
                handle_client(cfd);
                {
                    std::lock_guard<std::mutex> clk(clients_mu_);
                    active_client_fds_.erase(cfd);
                }
                ::close(cfd);
                active_workers_.fetch_sub(1);
            }).detach();
        } catch (const std::system_error &) {
            {
                std::lock_guard<std::mutex> clk(clients_mu_);
                active_client_fds_.erase(cfd);
            }
            ::close(cfd);
            active_workers_.fetch_sub(1);
        }
    }
}

void PhoneDropServer::handle_client(int client_fd) {
    struct timeval tv{30, 0};
    ::setsockopt(client_fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    ::setsockopt(client_fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

    std::string head_buf;
    head_buf.reserve(4096);
    char chunk[8192];
    size_t header_end = std::string::npos;

    while (running_.load() && head_buf.size() < 65536) {
        ssize_t n = ::recv(client_fd, chunk, sizeof(chunk), 0);
        if (n <= 0) return;
        head_buf.append(chunk, static_cast<size_t>(n));
        header_end = head_buf.find("\r\n\r\n");
        if (header_end != std::string::npos) break;
    }
    if (header_end == std::string::npos) {
        std::string r = build_http_response(400, "Bad Request", "text/plain; charset=utf-8", "Bad Request");
        send_all_fd(client_fd, r.data(), r.size());
        return;
    }

    const std::string header_str = head_buf.substr(0, header_end);
    const std::string body_prefix = head_buf.substr(header_end + 4);

    std::istringstream hss(header_str);
    std::string req_line;
    std::getline(hss, req_line);
    if (!req_line.empty() && req_line.back() == '\r') req_line.pop_back();

    std::string method, target;
    {
        std::istringstream rss(req_line);
        rss >> method >> target;
    }
    if (method.empty() || target.empty()) {
        std::string r = build_http_response(400, "Bad Request", "text/plain", "Bad Request");
        send_all_fd(client_fd, r.data(), r.size());
        return;
    }

    uint64_t content_length = 0;
    bool has_content_length = false;
    std::string range_hdr;
    std::string hline;
    while (std::getline(hss, hline)) {
        if (!hline.empty() && hline.back() == '\r') hline.pop_back();
        size_t col = hline.find(':');
        if (col == std::string::npos) continue;
        std::string hk = to_lower_ascii(trim_copy(hline.substr(0, col)));
        std::string hv = trim_copy(hline.substr(col + 1));
        if (hk == "content-length") {
            content_length = std::strtoull(hv.c_str(), nullptr, 10);
            has_content_length = true;
        } else if (hk == "range") {
            range_hdr = hv;
        }
    }

    std::string path = target;
    std::string query;
    size_t qpos = target.find('?');
    if (qpos != std::string::npos) {
        path = target.substr(0, qpos);
        query = target.substr(qpos + 1);
    }

    const std::string req_token = extract_query_param(query, "t");
    {
        std::lock_guard<std::mutex> lock(mu_);
        if (!validate_token_locked(req_token)) {
            std::string r = build_http_response(401, "Unauthorized", "text/plain; charset=utf-8",
                                                "Unauthorized: invalid or expired session token");
            send_all_fd(client_fd, r.data(), r.size());
            return;
        }
    }

    if (method == "GET" && path == "/") {
        std::string tok;
        {
            std::lock_guard<std::mutex> lock(mu_);
            tok = token_;
        }
        std::string r = build_http_response(200, "OK", "text/html; charset=utf-8", mobile_portal_html(tok));
        send_all_fd(client_fd, r.data(), r.size());
        return;
    }

    if (method == "GET" && path == "/api/files") {
        std::lock_guard<std::mutex> lock(mu_);
        std::ostringstream js;
        js << "{\"host\":\"SpinelOS\",\"shared\":[";
        for (size_t i = 0; i < shared_files_.size(); ++i) {
            if (i > 0) js << ",";
            const auto &f = shared_files_[i];
            js << "{\"id\":\"" << json_escape(f.id) << "\","
               << "\"name\":\"" << json_escape(f.name) << "\","
               << "\"size\":" << f.size << ","
               << "\"is_image\":" << (f.is_image ? "true" : "false") << "}";
        }
        js << "],\"received\":[";
        for (size_t i = 0; i < received_files_.size(); ++i) {
            if (i > 0) js << ",";
            const auto &f = received_files_[i];
            js << "{\"id\":\"" << json_escape(f.id) << "\","
               << "\"name\":\"" << json_escape(f.name) << "\","
               << "\"size\":" << f.size << ","
               << "\"received_at\":" << f.received_at << "}";
        }
        js << "],\"messages\":[";
        for (size_t i = 0; i < messages_.size(); ++i) {
            if (i > 0) js << ",";
            const auto &m = messages_[i];
            js << "{\"id\":\"" << json_escape(m.id) << "\","
               << "\"sender\":\"" << json_escape(m.sender) << "\","
               << "\"text\":\"" << json_escape(m.text) << "\","
               << "\"ts\":" << m.ts << "}";
        }
        js << "]}";
        std::string r = build_http_response(200, "OK", "application/json; charset=utf-8", js.str());
        send_all_fd(client_fd, r.data(), r.size());
        return;
    }

    if (method == "POST" && path == "/api/text") {
        if (!has_content_length || content_length > 65536) {
            std::string r = build_http_response(413, "Payload Too Large", "application/json", "{\"ok\":false}");
            send_all_fd(client_fd, r.data(), r.size());
            return;
        }
        std::string body = body_prefix;
        if (body.size() > content_length) body.resize(content_length);
        while (body.size() < content_length && running_.load()) {
            char bbuf[4096];
            size_t need = std::min(sizeof(bbuf), static_cast<size_t>(content_length - body.size()));
            ssize_t n = ::recv(client_fd, bbuf, need, 0);
            if (n <= 0) break;
            body.append(bbuf, static_cast<size_t>(n));
        }
        std::string clean = trim_copy(body);
        if (!clean.empty()) {
            std::lock_guard<std::mutex> lock(mu_);
            DropMessage m;
            m.id = "m" + std::to_string(next_seq_++);
            m.sender = "phone";
            m.text = clean;
            m.ts = static_cast<int64_t>(std::time(nullptr));
            messages_.push_back(std::move(m));
            if (messages_.size() > 50) {
                messages_.erase(messages_.begin(),
                                messages_.begin() + static_cast<std::ptrdiff_t>(messages_.size() - 50));
            }
        }
        std::string r = build_http_response(200, "OK", "application/json; charset=utf-8", "{\"ok\":true}");
        send_all_fd(client_fd, r.data(), r.size());
        return;
    }

    if (method == "POST" && path == "/api/upload") {
        if (!has_content_length) {
            std::string r = build_http_response(411, "Length Required", "application/json", "{\"ok\":false}");
            send_all_fd(client_fd, r.data(), r.size());
            return;
        }
        constexpr uint64_t kMaxUploadBytes = 16ULL * 1024ULL * 1024ULL * 1024ULL;
        constexpr uint64_t kMinFreeDiskReserveBytes = 512ULL * 1024ULL * 1024ULL;
        if (content_length > kMaxUploadBytes) {
            std::string r = build_http_response(413, "Payload Too Large", "application/json", "{\"ok\":false}");
            send_all_fd(client_fd, r.data(), r.size());
            return;
        }
        std::string clean_name = sanitize_drop_filename(extract_query_param(query, "name"));
        fs::path dir;
        {
            std::lock_guard<std::mutex> lock(mu_);
            dir = save_dir_;
        }

        std::error_code ec;
        fs::create_directories(dir, ec);
        const auto sp = fs::space(dir, ec);
        if (!ec && sp.available > 0 &&
            (sp.available <= kMinFreeDiskReserveBytes ||
             content_length > sp.available - kMinFreeDiskReserveBytes)) {
            std::string r = build_http_response(
                507, "Insufficient Storage", "application/json", "{\"ok\":false,\"error\":\"disk_full\"}");
            send_all_fd(client_fd, r.data(), r.size());
            return;
        }

        std::string xfer_id;
        {
            std::lock_guard<std::mutex> lock(mu_);
            xfer_id = "u" + std::to_string(next_seq_++);
            active_uploads_.push_back({xfer_id, clean_name, 0, content_length});
        }
        fs::path tmp_part = dir / (".spineldrop-" + xfer_id + "-" + random_token(4) + ".part");
        std::ofstream ofs(tmp_part, std::ios::binary | std::ios::trunc);
        if (!ofs.is_open()) {
            std::lock_guard<std::mutex> lock(mu_);
            active_uploads_.erase(
                std::remove_if(active_uploads_.begin(), active_uploads_.end(),
                               [&](const ActiveTransfer &a) { return a.id == xfer_id; }),
                active_uploads_.end());
            std::string r = build_http_response(500, "Internal Server Error", "application/json", "{\"ok\":false}");
            send_all_fd(client_fd, r.data(), r.size());
            return;
        }

        uint64_t written = 0;
        bool write_ok = true;
        if (!body_prefix.empty() && content_length > 0) {
            size_t take = std::min<size_t>(body_prefix.size(), static_cast<size_t>(content_length));
            ofs.write(body_prefix.data(), static_cast<std::streamsize>(take));
            if (!ofs) write_ok = false;
            written += take;
        }

        std::array<char, 65536> io_buf{};
        int64_t last_progress_ms = 0;
        while (write_ok && written < content_length && running_.load()) {
            size_t need = static_cast<size_t>(std::min<uint64_t>(io_buf.size(), content_length - written));
            ssize_t n = ::recv(client_fd, io_buf.data(), need, 0);
            if (n <= 0) {
                write_ok = false;
                break;
            }
            ofs.write(io_buf.data(), n);
            if (!ofs) {
                write_ok = false;
                break;
            }
            written += static_cast<uint64_t>(n);
            const int64_t now_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now().time_since_epoch()).count();
            if (now_ms - last_progress_ms >= 100 || written == content_length) {
                last_progress_ms = now_ms;
                std::lock_guard<std::mutex> lock(mu_);
                for (auto &a : active_uploads_) {
                    if (a.id == xfer_id) {
                        a.received_bytes = written;
                        break;
                    }
                }
            }
        }
        ofs.flush();
        ofs.close();

        auto erase_active = [&]() {
            active_uploads_.erase(
                std::remove_if(active_uploads_.begin(), active_uploads_.end(),
                               [&](const ActiveTransfer &a) { return a.id == xfer_id; }),
                active_uploads_.end());
        };

        if (!write_ok || written != content_length) {
            fs::remove(tmp_part, ec);
            {
                std::lock_guard<std::mutex> lock(mu_);
                erase_active();
            }
            std::string r = build_http_response(400, "Incomplete Upload", "application/json", "{\"ok\":false}");
            send_all_fd(client_fd, r.data(), r.size());
            return;
        }

        ReceivedFile rf;
        std::function<void(const ReceivedFile &)> cb;
        {
            std::lock_guard<std::mutex> lock(mu_);
            erase_active();
            fs::path final_path = resolve_unique_drop_path(dir, clean_name);
            fs::rename(tmp_part, final_path, ec);
            if (ec) {
                fs::remove(tmp_part, ec);
                std::string r = build_http_response(500, "Rename Failed", "application/json", "{\"ok\":false}");
                send_all_fd(client_fd, r.data(), r.size());
                return;
            }
            bool is_img = false;
            guess_mime_type(final_path.filename().string(), &is_img);
            rf.id = "r" + std::to_string(next_seq_++);
            rf.path = final_path.string();
            rf.name = final_path.filename().string();
            rf.size = written;
            rf.received_at = static_cast<int64_t>(std::time(nullptr));
            rf.is_image = is_img;
            received_files_.push_back(rf);
            if (received_files_.size() > 100) {
                received_files_.erase(received_files_.begin(),
                                      received_files_.begin() + static_cast<std::ptrdiff_t>(received_files_.size() - 100));
            }
            cb = on_file_received_;
        }

        if (cb) cb(rf);

        std::string body = "{\"ok\":true,\"id\":\"" + json_escape(rf.id) +
                           "\",\"name\":\"" + json_escape(rf.name) +
                           "\",\"size\":" + std::to_string(rf.size) + "}";
        std::string r = build_http_response(200, "OK", "application/json; charset=utf-8", body);
        send_all_fd(client_fd, r.data(), r.size());
        return;
    }

    if (method == "GET" && path.rfind("/api/download/", 0) == 0) {
        std::string fid = path.substr(14);
        SharedFile sf;
        bool found = false;
        {
            std::lock_guard<std::mutex> lock(mu_);
            for (const auto &item : shared_files_) {
                if (item.id == fid) {
                    sf = item;
                    found = true;
                    break;
                }
            }
        }
        if (!found) {
            std::string r = build_http_response(404, "Not Found", "text/plain", "Not Found");
            send_all_fd(client_fd, r.data(), r.size());
            return;
        }
        std::ifstream ifs(sf.path, std::ios::binary | std::ios::ate);
        if (!ifs.is_open()) {
            std::string r = build_http_response(404, "Not Found", "text/plain", "File unavailable");
            send_all_fd(client_fd, r.data(), r.size());
            return;
        }
        const uint64_t total_size = static_cast<uint64_t>(ifs.tellg());
        uint64_t start = 0;
        uint64_t end = (total_size > 0) ? (total_size - 1) : 0;
        bool partial = false;

        if (!range_hdr.empty() && to_lower_ascii(range_hdr).rfind("bytes=", 0) == 0 && total_size > 0) {
            std::string spec = range_hdr.substr(6);
            size_t comma = spec.find(',');
            if (comma != std::string::npos) spec = spec.substr(0, comma);
            size_t dash = spec.find('-');
            if (dash != std::string::npos) {
                std::string s_from = trim_copy(spec.substr(0, dash));
                std::string s_to = trim_copy(spec.substr(dash + 1));
                if (!s_from.empty()) {
                    start = std::strtoull(s_from.c_str(), nullptr, 10);
                    end = s_to.empty() ? (total_size - 1)
                                       : std::min<uint64_t>(total_size - 1, std::strtoull(s_to.c_str(), nullptr, 10));
                    if (start < total_size && start <= end) {
                        partial = true;
                    } else {
                        std::string r = build_http_response(
                            416, "Range Not Satisfiable", "text/plain", "",
                            "Content-Range: bytes */" + std::to_string(total_size) + "\r\n");
                        send_all_fd(client_fd, r.data(), r.size());
                        return;
                    }
                } else if (!s_to.empty()) {
                    uint64_t suffix = std::strtoull(s_to.c_str(), nullptr, 10);
                    if (suffix > 0) {
                        start = (suffix >= total_size) ? 0 : (total_size - suffix);
                        end = total_size - 1;
                        partial = true;
                    }
                }
            }
        }

        const uint64_t send_len = (total_size == 0) ? 0 : (end - start + 1);
        const bool is_active_doc =
            (sf.mime == "image/svg+xml" || sf.mime == "text/html" ||
             sf.mime == "application/xhtml+xml" || sf.mime == "text/xml" || sf.mime == "application/xml");
        const bool preview = (extract_query_param(query, "preview") == "1") && !is_active_doc;
        std::ostringstream hdr;
        hdr << "HTTP/1.1 " << (partial ? "206 Partial Content" : "200 OK") << "\r\n"
            << "Content-Type: " << sf.mime << "\r\n"
            << "X-Content-Type-Options: nosniff\r\n"
            << "Content-Security-Policy: sandbox\r\n"
            << "Accept-Ranges: bytes\r\n"
            << "Content-Length: " << send_len << "\r\n";
        if (partial) {
            hdr << "Content-Range: bytes " << start << "-" << end << "/" << total_size << "\r\n";
        }
        if (preview) {
            hdr << "Content-Disposition: inline\r\n";
        } else {
            hdr << "Content-Disposition: attachment; filename*=UTF-8''" << percent_encode(sf.name) << "\r\n";
        }
        hdr << "Cache-Control: no-store\r\nConnection: close\r\n\r\n";
        std::string hdr_str = hdr.str();
        if (!send_all_fd(client_fd, hdr_str.data(), hdr_str.size())) return;

        ifs.seekg(static_cast<std::streamoff>(start), std::ios::beg);
        std::array<char, 65536> io_buf{};
        uint64_t remaining = send_len;
        while (remaining > 0 && running_.load()) {
            size_t want = static_cast<size_t>(std::min<uint64_t>(io_buf.size(), remaining));
            ifs.read(io_buf.data(), static_cast<std::streamsize>(want));
            std::streamsize got = ifs.gcount();
            if (got <= 0) break;
            if (!send_all_fd(client_fd, io_buf.data(), static_cast<size_t>(got))) break;
            remaining -= static_cast<uint64_t>(got);
        }
        return;
    }

    std::string r = build_http_response(404, "Not Found", "text/plain", "Not Found");
    send_all_fd(client_fd, r.data(), r.size());
}

}  // namespace spinel::drop
