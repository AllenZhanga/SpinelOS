#include "screenshot/ocr.hpp"
#include "ai/llm_http.hpp"
#include "common.hpp"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <set>
#include <sstream>
#include <thread>
#include <vector>

namespace spinel::shot {
namespace {

bool decode_utf8_at(const std::string &s, std::size_t pos, std::uint32_t &cp, std::size_t &len) {
    if (pos >= s.size()) return false;
    const unsigned char b0 = static_cast<unsigned char>(s[pos]);
    if (b0 < 0x80) {
        cp = b0;
        len = 1;
        return true;
    }
    if ((b0 & 0xE0u) == 0xC0u && pos + 1 < s.size()) {
        const unsigned char b1 = static_cast<unsigned char>(s[pos + 1]);
        if ((b1 & 0xC0u) == 0x80u) {
            cp = ((b0 & 0x1Fu) << 6) | (b1 & 0x3Fu);
            len = 2;
            return true;
        }
    } else if ((b0 & 0xF0u) == 0xE0u && pos + 2 < s.size()) {
        const unsigned char b1 = static_cast<unsigned char>(s[pos + 1]);
        const unsigned char b2 = static_cast<unsigned char>(s[pos + 2]);
        if ((b1 & 0xC0u) == 0x80u && (b2 & 0xC0u) == 0x80u) {
            cp = ((b0 & 0x0Fu) << 12) | ((b1 & 0x3Fu) << 6) | (b2 & 0x3Fu);
            len = 3;
            return true;
        }
    } else if ((b0 & 0xF8u) == 0xF0u && pos + 3 < s.size()) {
        const unsigned char b1 = static_cast<unsigned char>(s[pos + 1]);
        const unsigned char b2 = static_cast<unsigned char>(s[pos + 2]);
        const unsigned char b3 = static_cast<unsigned char>(s[pos + 3]);
        if ((b1 & 0xC0u) == 0x80u && (b2 & 0xC0u) == 0x80u && (b3 & 0xC0u) == 0x80u) {
            cp = ((b0 & 0x07u) << 18) | ((b1 & 0x3Fu) << 12) | ((b2 & 0x3Fu) << 6) | (b3 & 0x3Fu);
            len = 4;
            return true;
        }
    }
    cp = b0;
    len = 1;
    return true;
}

bool is_cjk_glyph(std::uint32_t cp) {
    return (cp >= 0x4E00u && cp <= 0x9FFFu) ||   // CJK Unified Ideographs
           (cp >= 0x3400u && cp <= 0x4DBFu) ||   // CJK Extension A
           (cp >= 0x3000u && cp <= 0x303Fu) ||   // CJK Symbols & Punctuation
           (cp >= 0xFF00u && cp <= 0xFFEFu) ||   // Fullwidth Forms
           (cp >= 0x20000u && cp <= 0x2A6DFu);   // CJK Extension B
}

std::string clean_single_line(const std::string &line) {
    // Preserve leading indentation (useful when OCRing terminal/code screenshots).
    std::size_t indent = 0;
    while (indent < line.size() && (line[indent] == ' ' || line[indent] == '\t')) ++indent;
    std::size_t end = line.size();
    while (end > indent && (line[end - 1] == ' ' || line[end - 1] == '\t')) --end;
    if (indent >= end) return {};

    struct Token {
        std::size_t start = 0;
        std::size_t len = 0;
        std::uint32_t cp = 0;
    };
    std::vector<Token> toks;
    for (std::size_t p = indent; p < end;) {
        std::uint32_t cp = 0;
        std::size_t clen = 0;
        decode_utf8_at(line, p, cp, clen);
        toks.push_back({p, clen, cp});
        p += clen;
    }

    std::string out = line.substr(0, indent);
    for (std::size_t i = 0; i < toks.size(); ++i) {
        if (toks[i].cp == ' ') {
            // Look at nearest non-space neighbors.
            std::size_t next = i + 1;
            while (next < toks.size() && toks[next].cp == ' ') ++next;
            const bool prev_cjk = (i > 0) && is_cjk_glyph(toks[i - 1].cp);
            const bool next_cjk = (next < toks.size()) && is_cjk_glyph(toks[next].cp);
            if (prev_cjk && next_cjk) {
                i = next - 1;
                continue;
            }
        }
        out.append(line, toks[i].start, toks[i].len);
    }
    return out;
}

}  // namespace

std::string select_tesseract_langs(const std::string &list_langs_output) {
    std::set<std::string> langs;
    std::istringstream iss(list_langs_output);
    std::string line;
    while (std::getline(iss, line)) {
        std::string t = trim_copy(line);
        if (t.empty() || t.find(' ') != std::string::npos || t.find(':') != std::string::npos) continue;
        langs.insert(t);
    }
    const bool has_chi_sim = langs.count("chi_sim") > 0;
    const bool has_chi_tra = langs.count("chi_tra") > 0;
    const bool has_eng = langs.count("eng") > 0;
    if (has_chi_sim && has_eng) return "chi_sim+eng";
    if (has_chi_sim) return "chi_sim";
    if (has_chi_tra && has_eng) return "chi_tra+eng";
    if (has_eng) return "eng";
    if (has_chi_tra) return "chi_tra";
    return {};
}

std::string clean_ocr_text(const std::string &raw) {
    std::vector<std::string> lines;
    std::string cur;
    for (char ch : raw) {
        if (ch == '\r' || ch == '\f') continue;
        if (ch == '\n') {
            lines.push_back(clean_single_line(cur));
            cur.clear();
        } else {
            cur.push_back(ch);
        }
    }
    if (!cur.empty()) lines.push_back(clean_single_line(cur));

    std::size_t first = 0;
    while (first < lines.size() && lines[first].empty()) ++first;
    std::size_t last = lines.size();
    while (last > first && lines[last - 1].empty()) --last;

    std::ostringstream oss;
    bool prev_blank = false;
    for (std::size_t i = first; i < last; ++i) {
        if (lines[i].empty()) {
            if (prev_blank) continue;
            prev_blank = true;
        } else {
            prev_blank = false;
        }
        if (i > first) oss << '\n';
        oss << lines[i];
    }
    return oss.str();
}

bool run_local_ocr(const std::string &image_path, std::string &text_out, std::string &error_out) {
    text_out.clear();
    error_out.clear();

    if (image_path.empty() || image_path.front() == '-') {
        error_out = "无效的截图路径。";
        return false;
    }
    std::error_code ec;
    if (!std::filesystem::is_regular_file(image_path, ec)) {
        error_out = "截图文件不存在，无法识别文字。";
        return false;
    }
    if (!has_executable("tesseract")) {
        error_out = "未安装离线 OCR 引擎 tesseract，请先执行 sudo pacman -S tesseract tesseract-data-chi_sim tesseract-data-eng。";
        return false;
    }

    std::string langs_out;
    int langs_rc = 1;
    std::string lang_spec = "chi_sim+eng";
    if (run_argv_capture({"tesseract", "--list-langs"}, langs_out, langs_rc) && langs_rc == 0) {
        std::string chosen = select_tesseract_langs(langs_out);
        if (chosen.empty()) {
            error_out = "已安装 tesseract，但缺少语言数据（请安装 tesseract-data-chi_sim 与 tesseract-data-eng）。";
            return false;
        }
        lang_spec = std::move(chosen);
    }

    std::string raw_out;
    int rc = 1;
    if (!run_argv_capture({"tesseract", image_path, "stdout", "-l", lang_spec, "--psm", "6"}, raw_out, rc) || rc != 0) {
        error_out = raw_out.empty() ? "离线 OCR 识别失败。" : trim_copy(raw_out);
        return false;
    }

    text_out = clean_ocr_text(raw_out);
    if (text_out.empty()) {
        error_out = "未在当前截图中识别到清晰文字。";
        return false;
    }
    return true;
}

bool copy_ocr_text_to_clipboard(const std::string &text) {
    if (text.empty()) return false;
    bool ok = false;
    if (GdkDisplay *display = gdk_display_get_default()) {
        if (GdkClipboard *cb = gdk_display_get_clipboard(display)) {
            gdk_clipboard_set_text(cb, text.c_str());
            ok = true;
        }
    }
    if (has_executable("wl-copy")) {
        std::string dummy;
        int rc = 1;
        if (run_argv_stdin_capture({"wl-copy", "--type", "text/plain;charset=utf-8"}, text, dummy, rc) && rc == 0) {
            ok = true;
        }
    }
    return ok;
}

void show_ocr_result_dialog(GtkWindow *parent, const std::string &text, bool copied_already) {
    GtkWindow *dlg = GTK_WINDOW(gtk_window_new());
    gtk_window_set_title(dlg, "离线文字识别 (OCR)");
    gtk_window_set_default_size(dlg, 560, 380);
    if (parent) {
        gtk_window_set_transient_for(dlg, parent);
        gtk_window_set_modal(dlg, TRUE);
    }

    GtkWidget *root = gtk_box_new(GTK_ORIENTATION_VERTICAL, 12);
    gtk_widget_set_margin_start(root, 18);
    gtk_widget_set_margin_end(root, 18);
    gtk_widget_set_margin_top(root, 16);
    gtk_widget_set_margin_bottom(root, 16);
    gtk_window_set_child(dlg, root);

    const std::string banner = copied_already
        ? "✓ 离线识别完成，文字已自动复制到剪贴板（可直接粘贴或在下方局部选取）："
        : "离线识别完成（点击下方按钮复制）：";
    GtkWidget *hdr = gtk_label_new(banner.c_str());
    gtk_label_set_xalign(GTK_LABEL(hdr), 0.0f);
    gtk_label_set_wrap(GTK_LABEL(hdr), TRUE);
    gtk_box_append(GTK_BOX(root), hdr);

    GtkWidget *scroll = gtk_scrolled_window_new();
    gtk_widget_set_hexpand(scroll, TRUE);
    gtk_widget_set_vexpand(scroll, TRUE);
    gtk_scrolled_window_set_has_frame(GTK_SCROLLED_WINDOW(scroll), TRUE);

    GtkWidget *tv = gtk_text_view_new();
    gtk_text_view_set_wrap_mode(GTK_TEXT_VIEW(tv), GTK_WRAP_WORD_CHAR);
    gtk_text_view_set_left_margin(GTK_TEXT_VIEW(tv), 10);
    gtk_text_view_set_right_margin(GTK_TEXT_VIEW(tv), 10);
    gtk_text_view_set_top_margin(GTK_TEXT_VIEW(tv), 8);
    gtk_text_view_set_bottom_margin(GTK_TEXT_VIEW(tv), 8);
    GtkTextBuffer *buf = gtk_text_view_get_buffer(GTK_TEXT_VIEW(tv));
    gtk_text_buffer_set_text(buf, text.c_str(), static_cast<gint>(text.size()));
    gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(scroll), tv);
    gtk_box_append(GTK_BOX(root), scroll);

    GtkWidget *btn_row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
    gtk_widget_set_halign(btn_row, GTK_ALIGN_END);
    GtkWidget *trans_btn = gtk_button_new_with_label("AI 翻译");
    gtk_widget_set_tooltip_text(trans_btn, "按需调用已配置的轻模型，将识别结果自动中英互译");
    GtkWidget *explain_btn = gtk_button_new_with_label("AI 解释报错");
    gtk_widget_set_tooltip_text(explain_btn, "按需解析截图中的终端报错或代码异常，给出原因和修复建议");
    GtkWidget *copy_btn = gtk_button_new_with_label("复制全部文字");
    gtk_widget_add_css_class(copy_btn, "suggested-action");
    GtkWidget *close_btn = gtk_button_new_with_label("关闭");
    gtk_box_append(GTK_BOX(btn_row), trans_btn);
    gtk_box_append(GTK_BOX(btn_row), explain_btn);
    gtk_box_append(GTK_BOX(btn_row), copy_btn);
    gtk_box_append(GTK_BOX(btn_row), close_btn);
    gtk_box_append(GTK_BOX(root), btn_row);

    struct OcrDlgCtx {
        GtkTextBuffer *buf = nullptr;
        GtkLabel *hdr = nullptr;
        GtkWidget *trans_btn = nullptr;
        GtkWidget *explain_btn = nullptr;
        std::shared_ptr<std::atomic<bool>> alive = std::make_shared<std::atomic<bool>>(true);
    };
    auto *cctx = new OcrDlgCtx{buf, GTK_LABEL(hdr), trans_btn, explain_btn};
    g_object_set_data_full(G_OBJECT(dlg), "ocr-dlg-ctx", cctx, +[](gpointer p) {
        auto *c = static_cast<OcrDlgCtx *>(p);
        c->alive->store(false);
        delete c;
    });

    auto on_trans_clicked = +[](GtkButton *, gpointer d) {
        auto *c = static_cast<OcrDlgCtx *>(d);
        if (!c || !c->buf) return;
        GtkTextIter s0;
        GtkTextIter s1;
        gtk_text_buffer_get_bounds(c->buf, &s0, &s1);
        g_autofree char *raw = gtk_text_buffer_get_text(c->buf, &s0, &s1, FALSE);
        std::string src = trim_copy(raw ? raw : "");
        if (src.empty()) return;
        if (src.size() > 8000) src.resize(8000);
        gtk_widget_set_sensitive(c->trans_btn, FALSE);
        gtk_widget_set_sensitive(c->explain_btn, FALSE);
        gtk_label_set_text(c->hdr, "正在 AI 翻译…");
        struct AiRes {
            OcrDlgCtx *c;
            std::shared_ptr<std::atomic<bool>> alive;
            bool ok;
            std::string content;
            std::string err;
        };
        auto alive = c->alive;
        std::thread([c, alive, src]() {
            auto cfg = spinel::ai::load_llm_client_config();
            cfg.timeout_ms = std::max(cfg.timeout_ms, 20000);
            auto *r = new AiRes{c, alive, false, "", ""};
            r->ok = spinel::ai::call_openai_chat_simple(
                cfg,
                "精准翻译用户输入：若以英文为主则译为自然简体中文，若以中文为主则译为地道英文。保留代码与专有名词，直接输出译文。",
                src, 1024, r->content, r->err);
            g_idle_add(+[](gpointer p) -> gboolean {
                std::unique_ptr<AiRes> res(static_cast<AiRes *>(p));
                if (!res->alive->load()) return G_SOURCE_REMOVE;
                gtk_widget_set_sensitive(res->c->trans_btn, TRUE);
                gtk_widget_set_sensitive(res->c->explain_btn, TRUE);
                if (!res->ok) {
                    gtk_label_set_text(res->c->hdr, ("⚠ " + res->err).c_str());
                    return G_SOURCE_REMOVE;
                }
                std::string ans = trim_copy(res->content);
                GtkTextIter end;
                gtk_text_buffer_get_end_iter(res->c->buf, &end);
                std::string append_txt = "\n\n─── AI 翻译 ───\n" + ans;
                gtk_text_buffer_insert(res->c->buf, &end, append_txt.c_str(), -1);
                copy_ocr_text_to_clipboard(ans);
                gtk_label_set_text(res->c->hdr, "✓ AI 翻译完成，译文已复制到剪贴板。");
                return G_SOURCE_REMOVE;
            }, r);
        }).detach();
    };
    auto on_explain_clicked = +[](GtkButton *, gpointer d) {
        auto *c = static_cast<OcrDlgCtx *>(d);
        if (!c || !c->buf) return;
        GtkTextIter s0;
        GtkTextIter s1;
        gtk_text_buffer_get_bounds(c->buf, &s0, &s1);
        g_autofree char *raw = gtk_text_buffer_get_text(c->buf, &s0, &s1, FALSE);
        std::string src = trim_copy(raw ? raw : "");
        if (src.empty()) return;
        if (src.size() > 8000) src.resize(8000);
        gtk_widget_set_sensitive(c->trans_btn, FALSE);
        gtk_widget_set_sensitive(c->explain_btn, FALSE);
        gtk_label_set_text(c->hdr, "正在 AI 解释报错…");
        struct AiRes {
            OcrDlgCtx *c;
            std::shared_ptr<std::atomic<bool>> alive;
            bool ok;
            std::string content;
            std::string err;
        };
        auto alive = c->alive;
        std::thread([c, alive, src]() {
            auto cfg = spinel::ai::load_llm_client_config();
            cfg.timeout_ms = std::max(cfg.timeout_ms, 20000);
            auto *r = new AiRes{c, alive, false, "", ""};
            r->ok = spinel::ai::call_openai_chat_simple(
                cfg,
                "你是资深 Linux 与全栈排障专家。用简体中文简洁给出截图文本的：1. 直接报错原因 2. 建议修复步骤或命令。直击重点，不废话。",
                src, 1024, r->content, r->err);
            g_idle_add(+[](gpointer p) -> gboolean {
                std::unique_ptr<AiRes> res(static_cast<AiRes *>(p));
                if (!res->alive->load()) return G_SOURCE_REMOVE;
                gtk_widget_set_sensitive(res->c->trans_btn, TRUE);
                gtk_widget_set_sensitive(res->c->explain_btn, TRUE);
                if (!res->ok) {
                    gtk_label_set_text(res->c->hdr, ("⚠ " + res->err).c_str());
                    return G_SOURCE_REMOVE;
                }
                std::string ans = trim_copy(res->content);
                GtkTextIter end;
                gtk_text_buffer_get_end_iter(res->c->buf, &end);
                std::string append_txt = "\n\n─── AI 报错解析 ───\n" + ans;
                gtk_text_buffer_insert(res->c->buf, &end, append_txt.c_str(), -1);
                copy_ocr_text_to_clipboard(ans);
                gtk_label_set_text(res->c->hdr, "✓ AI 解析完成，建议已复制到剪贴板。");
                return G_SOURCE_REMOVE;
            }, r);
        }).detach();
    };
    auto on_copy_clicked = +[](GtkButton *, gpointer d) {
        auto *c = static_cast<OcrDlgCtx *>(d);
        if (!c || !c->buf) return;
        GtkTextIter start;
        GtkTextIter end;
        gtk_text_buffer_get_bounds(c->buf, &start, &end);
        g_autofree char *cur = gtk_text_buffer_get_text(c->buf, &start, &end, FALSE);
        if (cur && *cur && copy_ocr_text_to_clipboard(cur)) {
            gtk_label_set_text(c->hdr, "✓ 已复制当前文本到剪贴板。");
        }
    };
    g_signal_connect(trans_btn, "clicked", G_CALLBACK(on_trans_clicked), cctx);
    g_signal_connect(explain_btn, "clicked", G_CALLBACK(on_explain_clicked), cctx);
    g_signal_connect(copy_btn, "clicked", G_CALLBACK(on_copy_clicked), cctx);
    g_signal_connect(close_btn, "clicked", G_CALLBACK(+[](GtkButton *, gpointer d) {
        gtk_window_close(GTK_WINDOW(d));
    }), dlg);

    GtkEventController *keys = gtk_event_controller_key_new();
    g_signal_connect(keys, "key-pressed", G_CALLBACK(+[](GtkEventControllerKey *, guint key, guint, GdkModifierType, gpointer d) -> gboolean {
        if (key == GDK_KEY_Escape) {
            gtk_window_close(GTK_WINDOW(d));
            return TRUE;
        }
        return FALSE;
    }), dlg);
    gtk_widget_add_controller(GTK_WIDGET(dlg), keys);

    gtk_window_present(dlg);
}

}  // namespace spinel::shot
