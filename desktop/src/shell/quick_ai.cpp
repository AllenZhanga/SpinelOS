#include "shell/quick_ai.hpp"
#include "shell/shell_internal.hpp"
#include "ai/llm_http.hpp"
#include "common.hpp"
#include "spinel_dialog.hpp"

#include <atomic>
#include <memory>
#include <string>
#include <thread>

namespace shell_internal {
namespace {

std::string read_clipboard_for_quick_ai() {
    std::string out;
    int rc = 1;
    if (has_executable("wl-paste")) {
        if (run_argv_capture({"wl-paste", "--no-newline", "--type", "text/plain"}, out, rc) && rc == 0 && !trim_copy(out).empty()) {
            return out;
        }
        out.clear();
        if (run_argv_capture({"wl-paste", "--no-newline"}, out, rc) && rc == 0 && !trim_copy(out).empty()) {
            return out;
        }
        out.clear();
        if (run_argv_capture({"wl-paste", "--primary", "--no-newline"}, out, rc) && rc == 0 && !trim_copy(out).empty()) {
            return out;
        }
    }
    return {};
}

bool write_clipboard_quick_ai(const std::string &text) {
    if (GdkDisplay *disp = gdk_display_get_default()) {
        if (GdkClipboard *cb = gdk_display_get_clipboard(disp)) {
            gdk_clipboard_set_text(cb, text.c_str());
        }
    }
    if (has_executable("wl-copy")) {
        std::string dummy;
        int rc = 1;
        return run_argv_stdin_capture({"wl-copy"}, text, dummy, rc) && rc == 0;
    }
    return true;
}

struct QuickAiState {
    GtkWindow *win = nullptr;
    GtkTextView *src_view = nullptr;
    GtkTextView *out_view = nullptr;
    GtkEntry *custom_entry = nullptr;
    GtkLabel *status_lbl = nullptr;
    GtkWidget *copy_btn = nullptr;
    std::shared_ptr<std::atomic<bool>> alive = std::make_shared<std::atomic<bool>>(true);
    std::atomic<uint64_t> req_gen{0};
    std::string last_output;
};

void run_quick_ai_prompt(QuickAiState *st,
                         const std::string &label,
                         const std::string &system_prompt,
                         const std::string &user_override = "") {
    if (!st || !st->src_view || !st->out_view) return;
    GtkTextBuffer *sbuf = gtk_text_view_get_buffer(st->src_view);
    GtkTextIter s0;
    GtkTextIter s1;
    gtk_text_buffer_get_bounds(sbuf, &s0, &s1);
    g_autofree char *raw = gtk_text_buffer_get_text(sbuf, &s0, &s1, FALSE);
    std::string src = trim_copy(raw ? raw : "");
    if (src.empty()) {
        gtk_label_set_text(st->status_lbl, "剪贴板为空，请先复制文本或直接粘贴到上方输入框。");
        return;
    }
    if (src.size() > 12000) {
        src.resize(12000);
        src += "\n...(已截断)";
    }

    uint64_t gen = ++st->req_gen;
    gtk_label_set_text(st->status_lbl, ("正在" + label + "…").c_str());
    GtkTextBuffer *obuf = gtk_text_view_get_buffer(st->out_view);
    gtk_text_buffer_set_text(obuf, "思考中…", -1);
    gtk_widget_set_sensitive(st->copy_btn, FALSE);

    auto alive = st->alive;
    std::string user_msg = user_override.empty() ? src : (user_override + "\n\n---\n" + src);

    struct Reply {
        QuickAiState *st;
        std::shared_ptr<std::atomic<bool>> alive;
        uint64_t gen;
        std::string label;
        bool ok;
        std::string content;
        std::string err;
    };

    std::thread([st, alive, gen, label, system_prompt, user_msg]() {
        auto cfg = spinel::ai::load_llm_client_config();
        cfg.timeout_ms = std::max(cfg.timeout_ms, 20000);
        auto *r = new Reply{st, alive, gen, label, false, "", ""};
        r->ok = spinel::ai::call_openai_chat_simple(cfg, system_prompt, user_msg, 1200, r->content, r->err);
        g_idle_add(+[](gpointer d) -> gboolean {
            std::unique_ptr<Reply> rep(static_cast<Reply *>(d));
            if (!rep->alive->load() || rep->st->req_gen.load() != rep->gen) return G_SOURCE_REMOVE;
            GtkTextBuffer *buf = gtk_text_view_get_buffer(rep->st->out_view);
            if (!rep->ok) {
                gtk_label_set_text(rep->st->status_lbl, ("失败: " + rep->err).c_str());
                gtk_text_buffer_set_text(buf, rep->err.c_str(), -1);
                return G_SOURCE_REMOVE;
            }
            rep->st->last_output = trim_copy(rep->content);
            gtk_text_buffer_set_text(buf, rep->st->last_output.c_str(), -1);
            gtk_widget_set_sensitive(rep->st->copy_btn, TRUE);
            gtk_label_set_text(rep->st->status_lbl, ("✓ " + rep->label + "完成 · 按 Enter 或点下方按钮复制").c_str());
            return G_SOURCE_REMOVE;
        }, r);
    }).detach();
}

}  // namespace

void open_quick_ai_window(NativeShellState *ns) {
    GtkWindow *win = GTK_WINDOW(gtk_window_new());
    gtk_window_set_title(win, "剪贴板 AI 快捷处理");
    gtk_window_set_default_size(win, 580, 480);
    gtk_window_set_resizable(win, TRUE);

    SpinelThemeColors th = spinel_load_theme_colors();
    if (GdkDisplay *disp = gtk_widget_get_display(GTK_WIDGET(win))) {
        spinel_sync_gtk_color_scheme(disp, th.is_light);
    }

    auto *st = new QuickAiState();
    st->win = win;

    GtkWidget *root = gtk_box_new(GTK_ORIENTATION_VERTICAL, 10);
    gtk_widget_set_margin_top(root, 14);
    gtk_widget_set_margin_bottom(root, 14);
    gtk_widget_set_margin_start(root, 16);
    gtk_widget_set_margin_end(root, 16);

    GtkWidget *hdr = gtk_label_new("剪贴板文本（可直接编辑，点下方动作 1 秒处理）");
    gtk_widget_set_halign(hdr, GTK_ALIGN_START);
    gtk_box_append(GTK_BOX(root), hdr);

    GtkWidget *src_scroll = gtk_scrolled_window_new();
    gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(src_scroll), GTK_POLICY_AUTOMATIC, GTK_POLICY_AUTOMATIC);
    gtk_widget_set_size_request(src_scroll, -1, 118);
    GtkWidget *src_tv = gtk_text_view_new();
    gtk_text_view_set_wrap_mode(GTK_TEXT_VIEW(src_tv), GTK_WRAP_WORD_CHAR);
    gtk_text_view_set_left_margin(GTK_TEXT_VIEW(src_tv), 8);
    gtk_text_view_set_right_margin(GTK_TEXT_VIEW(src_tv), 8);
    gtk_text_view_set_top_margin(GTK_TEXT_VIEW(src_tv), 6);
    gtk_text_view_set_bottom_margin(GTK_TEXT_VIEW(src_tv), 6);
    std::string clip = read_clipboard_for_quick_ai();
    if (!clip.empty()) {
        gtk_text_buffer_set_text(gtk_text_view_get_buffer(GTK_TEXT_VIEW(src_tv)), clip.c_str(), -1);
    }
    st->src_view = GTK_TEXT_VIEW(src_tv);
    gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(src_scroll), src_tv);
    gtk_box_append(GTK_BOX(root), src_scroll);

    GtkWidget *act_row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
    struct PresetAction {
        const char *btn_label;
        const char *run_label;
        const char *sys_prompt;
    };
    static constexpr PresetAction kPresets[] = {
        {
            "翻译 (中↔英)",
            "翻译",
            "你是一个精准的技术与日常翻译助手。若输入以英文为主则翻译为自然流畅的简体中文；若以中文为主则翻译为地道英文。保留专有名词、代码与命令，直接输出译文，不要多余解释。"
        },
        {
            "总结 3 条",
            "总结",
            "用简体中文将用户提供的文本提炼为最多 3 条最核心的要点（使用简短项目符号），直击结论，不废话。"
        },
        {
            "润色回复",
            "润色",
            "在不改变原意的前提下，将用户输入润色为清晰、自然、得体的书面表达（去掉口癖和冗余），直接输出润色后的正文。"
        },
        {
            "解释代码/报错",
            "解释报错",
            "你是一位资深 Linux 与全栈工程师。用简体中文简洁说明这段报错或代码的直接原因，并给出最关键的排查或修复建议（若有修复命令用代码块给出）。"
        }
    };

    for (size_t i = 0; i < sizeof(kPresets) / sizeof(kPresets[0]); ++i) {
        GtkWidget *b = gtk_button_new_with_label(kPresets[i].btn_label);
        if (i == 0) gtk_widget_add_css_class(b, "suggested-action");
        g_object_set_data(G_OBJECT(b), "qai-idx", GSIZE_TO_POINTER(i));
        auto on_preset = +[](GtkButton *btn, gpointer d) {
            auto *s = static_cast<QuickAiState *>(d);
            size_t idx = GPOINTER_TO_SIZE(g_object_get_data(G_OBJECT(btn), "qai-idx"));
            if (idx < sizeof(kPresets) / sizeof(kPresets[0])) {
                run_quick_ai_prompt(s, kPresets[idx].run_label, kPresets[idx].sys_prompt);
            }
        };
        g_signal_connect(b, "clicked", G_CALLBACK(on_preset), st);
        gtk_box_append(GTK_BOX(act_row), b);
    }
    gtk_box_append(GTK_BOX(root), act_row);

    GtkWidget *custom_entry = gtk_entry_new();
    gtk_entry_set_placeholder_text(GTK_ENTRY(custom_entry), "或输入自定义指令（如：改写成邮件、提取所有 IP）并按回车…");
    st->custom_entry = GTK_ENTRY(custom_entry);
    auto on_custom = +[](GtkEntry *e, gpointer d) {
        auto *s = static_cast<QuickAiState *>(d);
        std::string inst = trim_copy(gtk_editable_get_text(GTK_EDITABLE(e)));
        if (inst.empty()) return;
        run_quick_ai_prompt(s, "处理",
                            "按照用户要求简洁直接地处理下方文本，使用简体中文回复（除非用户要求其他语言），直接输出结果。",
                            "要求：" + inst);
    };
    g_signal_connect(custom_entry, "activate", G_CALLBACK(on_custom), st);
    gtk_box_append(GTK_BOX(root), custom_entry);

    GtkWidget *status = gtk_label_new(clip.empty()
                                          ? "提示：剪贴板当前为空，可粘贴任意文本后选择动作"
                                          : "已载入剪贴板文本 · 选择上方动作开始");
    gtk_widget_set_halign(status, GTK_ALIGN_START);
    st->status_lbl = GTK_LABEL(status);
    gtk_box_append(GTK_BOX(root), status);

    GtkWidget *out_scroll = gtk_scrolled_window_new();
    gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(out_scroll), GTK_POLICY_AUTOMATIC, GTK_POLICY_AUTOMATIC);
    gtk_widget_set_vexpand(out_scroll, TRUE);
    GtkWidget *out_tv = gtk_text_view_new();
    gtk_text_view_set_wrap_mode(GTK_TEXT_VIEW(out_tv), GTK_WRAP_WORD_CHAR);
    gtk_text_view_set_left_margin(GTK_TEXT_VIEW(out_tv), 8);
    gtk_text_view_set_right_margin(GTK_TEXT_VIEW(out_tv), 8);
    gtk_text_view_set_top_margin(GTK_TEXT_VIEW(out_tv), 6);
    gtk_text_view_set_bottom_margin(GTK_TEXT_VIEW(out_tv), 6);
    st->out_view = GTK_TEXT_VIEW(out_tv);
    gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(out_scroll), out_tv);
    gtk_box_append(GTK_BOX(root), out_scroll);

    GtkWidget *footer = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
    gtk_widget_set_halign(footer, GTK_ALIGN_END);
    GtkWidget *close_btn = gtk_button_new_with_label("关闭 (Esc)");
    GtkWidget *copy_btn = gtk_button_new_with_label("复制结果并关闭");
    gtk_widget_add_css_class(copy_btn, "suggested-action");
    gtk_widget_set_sensitive(copy_btn, FALSE);
    st->copy_btn = copy_btn;

    auto on_copy_close = +[](GtkButton *, gpointer d) {
        auto *s = static_cast<QuickAiState *>(d);
        GtkTextBuffer *buf = gtk_text_view_get_buffer(s->out_view);
        GtkTextIter a;
        GtkTextIter b;
        gtk_text_buffer_get_bounds(buf, &a, &b);
        g_autofree char *txt = gtk_text_buffer_get_text(buf, &a, &b, FALSE);
        if (txt && *txt) write_clipboard_quick_ai(txt);
        gtk_window_close(s->win);
    };
    g_signal_connect(copy_btn, "clicked", G_CALLBACK(on_copy_close), st);
    g_signal_connect(close_btn, "clicked", G_CALLBACK(+[](GtkButton *, gpointer d) {
        gtk_window_close(static_cast<QuickAiState *>(d)->win);
    }), st);
    gtk_box_append(GTK_BOX(footer), close_btn);
    gtk_box_append(GTK_BOX(footer), copy_btn);
    gtk_box_append(GTK_BOX(root), footer);

    GtkEventController *keys = gtk_event_controller_key_new();
    auto on_key = +[](GtkEventControllerKey *, guint key, guint, GdkModifierType, gpointer d) -> gboolean {
        auto *s = static_cast<QuickAiState *>(d);
        if (key == GDK_KEY_Escape) {
            gtk_window_close(s->win);
            return TRUE;
        }
        return FALSE;
    };
    g_signal_connect(keys, "key-pressed", G_CALLBACK(on_key), st);
    gtk_widget_add_controller(GTK_WIDGET(win), keys);

    g_signal_connect(win, "destroy", G_CALLBACK(+[](GtkWidget *, gpointer d) {
        auto *s = static_cast<QuickAiState *>(d);
        s->alive->store(false);
        delete s;
    }), st);

    gtk_window_set_child(win, root);
    if (ns && ns->desktop_win) {
        gtk_window_set_application(win, gtk_window_get_application(ns->desktop_win));
    }
    gtk_window_present(win);
}

}  // namespace shell_internal
