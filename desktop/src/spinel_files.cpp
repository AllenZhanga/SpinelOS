#include "common.hpp"
#include "file_associations.hpp"
#include "files_app_registry.hpp"
#include "files_appimage.hpp"
#include "files_appimage_dialog.hpp"
#include "files_ops.hpp"
#include "files_clipboard.hpp"
#include "files_directory_model.hpp"
#include "files_network.hpp"
#include "files_network_dialog.hpp"
#include "files_open_with.hpp"
#include "files_quick_look.hpp"
#include "files_theme.hpp"
#include "files_transfer_window.hpp"
#include "files_properties_window.hpp"
#include "files_windows_actions.hpp"
#include "process_task.hpp"
#include "spinel_dialog.hpp"
#include "sandbox_manager.hpp"
#include "wine_launcher.hpp"
#include "windows_runtime_window.hpp"
#include "windows_apps_window.hpp"
#include "linux_pkg_window.hpp"

#include <gtk/gtk.h>

#include <dirent.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cerrno>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <functional>
#include <memory>
#include <set>
#include <sstream>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>
#include <utility>

namespace fs = std::filesystem;

namespace {

using spinel::files::DirItem;
using spinel::files::scan_dir_posix;

struct MountItem {
    std::string label;
    fs::path mount_path;
    std::string device;
    bool removable = false;
};

inline const fs::path &computer_home_path() {
    static const fs::path p("spinel://computer");
    return p;
}

inline bool is_computer_home(const fs::path &p) {
    return p == computer_home_path();
}

// Lightweight GObject wrapper so GListStore + GtkListView/GtkGridView virtualize 100k+ items effortlessly
struct _SpinelFileObj {
    GObject parent_instance;
    DirItem *item;
};

struct _SpinelFileObjClass {
    GObjectClass parent_class;
};

static GType spinel_file_obj_get_type(void);
G_DEFINE_TYPE(_SpinelFileObj, spinel_file_obj, G_TYPE_OBJECT)

static void spinel_file_obj_finalize(GObject *obj) {
    auto *self = reinterpret_cast<_SpinelFileObj *>(obj);
    delete self->item;
    self->item = nullptr;
    G_OBJECT_CLASS(spinel_file_obj_parent_class)->finalize(obj);
}

static void spinel_file_obj_class_init(_SpinelFileObjClass *klass) {
    G_OBJECT_CLASS(klass)->finalize = spinel_file_obj_finalize;
}

static void spinel_file_obj_init(_SpinelFileObj *self) {
    self->item = nullptr;
}

static _SpinelFileObj *spinel_file_obj_new(const DirItem &src) {
    auto *obj = static_cast<_SpinelFileObj *>(g_object_new(spinel_file_obj_get_type(), nullptr));
    obj->item = new DirItem(src);
    return obj;
}

struct FilesWin;

struct DirectoryColumn {
    FilesWin *window = nullptr;
    std::shared_ptr<std::atomic<bool>> alive;
    fs::path path;
    GtkWidget *box = nullptr;
    GtkWidget *view = nullptr;
    GtkWidget *message = nullptr;
    GListStore *store = nullptr;
    GtkMultiSelection *selection = nullptr;
    std::vector<DirItem> items;
    std::string error;
    uint64_t generation = 0;
    GCancellable *scan_cancel = nullptr;
    bool loading = true;
    bool updating = false;

    ~DirectoryColumn() {
        if (scan_cancel) {
            g_cancellable_cancel(scan_cancel);
            g_clear_object(&scan_cancel);
        }
        g_signal_handlers_disconnect_by_data(selection, this);
        g_clear_object(&selection);
    }
    bool keyboard_focus_pending = false;
};

struct TabState {
    fs::path dir;
    std::vector<fs::path> history;
    int hist_idx = -1;
    bool grid_mode = false;
    bool column_mode = true;
    std::string filter;
};

struct SplitPane {
    bool visible = false;
    fs::path dir;
    std::vector<fs::path> history;
    int hist_idx = -1;
    std::vector<DirItem> items;
    GtkWidget *root = nullptr;
    GtkWidget *path_lbl = nullptr;
    GtkWidget *btn_back = nullptr;
    GtkWidget *btn_up = nullptr;
    GtkWidget *list_view = nullptr;
    GListStore *store = nullptr;
    GtkMultiSelection *selection = nullptr;
    GCancellable *scan_cancel = nullptr;
    uint64_t scan_gen = 0;
};

struct FilesWin {
    GtkApplication *app = nullptr;
    GtkWindow *win = nullptr;
    guint search_timer = 0;

    std::shared_ptr<std::atomic<bool>> alive = std::make_shared<std::atomic<bool>>(true);
    std::shared_ptr<std::atomic<uint64_t>> scan_gen = std::make_shared<std::atomic<uint64_t>>(0);
    GCancellable *scan_cancel = nullptr;

    GtkWidget *root = nullptr;
    GtkWidget *tab_bar = nullptr;
    GtkWidget *tab_items_box = nullptr;
    GtkWidget *btn_new_tab = nullptr;
    GtkWidget *btn_split = nullptr;
    GtkWidget *btn_back = nullptr;
    GtkWidget *btn_fwd = nullptr;
    GtkWidget *btn_up = nullptr;
    GtkWidget *btn_view_mode = nullptr;
    GtkWidget *view_mode_btns[3] = {nullptr, nullptr, nullptr};
    bool syncing_view_buttons = false;
    GtkWidget *btn_hidden = nullptr;
    GtkWidget *btn_new_dir = nullptr;
    GtkWidget *btn_path_edit = nullptr;
    GtkWidget *btn_restore_trash = nullptr;
    GtkWidget *btn_empty_trash = nullptr;
    spinel::files::QuickLookState quick_look;

    GtkWidget *crumb_scroll = nullptr;
    GtkWidget *crumb_box = nullptr;
    GtkWidget *path_entry = nullptr;
    GtkWidget *search_entry = nullptr;

    GtkWidget *places_box = nullptr;
    GtkWidget *drives_box = nullptr;
    GtkWidget *network_box = nullptr;
    GtkWidget *split_paned = nullptr;
    GtkWidget *content_scroll = nullptr;
    GtkWidget *home_box = nullptr;
    GtkWidget *list_view = nullptr;
    GtkWidget *grid_view = nullptr;
    GtkWidget *view_stack = nullptr;
    GtkWidget *columns_box = nullptr;
    GtkWidget *columns_scroll = nullptr;
    std::vector<std::shared_ptr<DirectoryColumn>> columns;
    DirectoryColumn *active_column = nullptr;
    bool column_mode = true;
    GtkWidget *status_label = nullptr;

    std::vector<TabState> tabs;
    size_t active_tab = 0;
    SplitPane split;

    std::vector<spinel::files::DiskVolumeInfo> home_volumes;

    bool pick_dir_mode = false;
    std::string *pick_dir_out = nullptr;
    GtkWidget *pick_label = nullptr;

    GListStore *store = nullptr;
    GtkMultiSelection *selection = nullptr;

    fs::path current_dir;
    std::vector<fs::path> history;
    int hist_idx = -1;
    std::vector<DirItem> items;
    size_t visible_count = 0;
    fs::path selected_path;
    std::vector<fs::path> selected_paths;
    std::uintmax_t selected_bytes = 0;
    fs::path pending_select;
    bool show_hidden = false;
    bool grid_mode = false;
    bool path_edit_mode = false;
    bool scanning = false;

    GCancellable *paste_cancel = nullptr;

    std::unordered_map<std::string, GdkTexture *> thumb_cache;
    std::vector<std::string> thumb_lru;
    std::unordered_set<std::string> thumb_inflight;
    std::string last_published_ctx_key;
};

using namespace spinel::files;

FileBadge classify_item(const DirItem &it) {
    return classify_path_badge(it.path, it.is_dir, it.is_exec);
}

std::vector<MountItem> scan_external_mounts() {
    std::vector<MountItem> res;
    std::ifstream ifs("/proc/mounts");
    if (!ifs.is_open()) return res;
    std::set<std::string> seen;
    std::string line;
    while (std::getline(ifs, line)) {
        std::istringstream iss(line);
        std::string dev, mp, fstype;
        if (!(iss >> dev >> mp >> fstype)) continue;
        std::string clean_mp;
        for (size_t i = 0; i < mp.size(); ++i) {
            if (mp[i] == '\\' && i + 3 < mp.size() && mp.substr(i + 1, 3) == "040") {
                clean_mp.push_back(' ');
                i += 3;
            } else {
                clean_mp.push_back(mp[i]);
            }
        }
        bool is_media = (clean_mp.rfind("/run/media/", 0) == 0 || clean_mp.rfind("/media/", 0) == 0);
        bool is_mnt = (clean_mp.rfind("/mnt/", 0) == 0);
        if (!is_media && !is_mnt) continue;
        if (!seen.insert(clean_mp).second) continue;

        fs::path p(clean_mp);
        std::string lbl = p.filename().string();
        if (lbl.empty()) lbl = clean_mp;
        res.push_back({lbl, p, dev, is_media || dev.rfind("/dev/sd", 0) == 0 || dev.rfind("/dev/nvme", 0) == 0});
    }
    return res;
}

void clear_box_children(GtkWidget *box) {
    if (!box) return;
    while (GtkWidget *c = gtk_widget_get_first_child(box)) {
        gtk_box_remove(GTK_BOX(box), c);
    }
}

void navigate_to(FilesWin *fw, const fs::path &dir, bool record_history = true);
void refresh_current_dir(FilesWin *fw);
void refresh_columns(FilesWin *fw);
void filter_columns(FilesWin *fw);
void navigate_columns(FilesWin *fw, const fs::path &path);
void trim_columns(FilesWin *fw, size_t keep);
void rebuild_tab_bar(FilesWin *fw);
void open_new_tab(FilesWin *fw, const fs::path &dir);
void close_tab(FilesWin *fw, size_t idx);
void switch_to_tab(FilesWin *fw, size_t idx);
void refresh_split_pane(FilesWin *fw);
void navigate_split_pane(FilesWin *fw, const fs::path &dir, bool record_history = true);
void set_split_view_visible(FilesWin *fw, bool visible);

GtkSelectionModel *active_selection(FilesWin *fw) {
    if (fw->column_mode && fw->active_column && !is_computer_home(fw->current_dir)) {
        return GTK_SELECTION_MODEL(fw->active_column->selection);
    }
    return GTK_SELECTION_MODEL(fw->selection);
}

std::vector<fs::path> get_selected_paths(FilesWin *fw) {
    std::vector<fs::path> res;
    if (!fw || !active_selection(fw)) return res;
    GtkSelectionModel *selection = active_selection(fw);
    GtkBitset *bs = gtk_selection_model_get_selection(selection);
    if (!bs) return res;
    GtkBitsetIter iter{};
    guint pos = 0;
    if (gtk_bitset_iter_init_first(&iter, bs, &pos)) {
        do {
            auto *fobj = reinterpret_cast<_SpinelFileObj *>(g_list_model_get_item(G_LIST_MODEL(selection), pos));
            if (fobj) {
                if (fobj->item) res.push_back(fobj->item->path);
                g_object_unref(fobj);
            }
        } while (gtk_bitset_iter_next(&iter, &pos));
    }
    gtk_bitset_unref(bs);
    return res;
}

void sync_selection_cache(FilesWin *fw) {
    if (!fw) return;
    fw->selected_paths = get_selected_paths(fw);
    fw->selected_bytes = 0;
    if (active_selection(fw)) {
        GtkBitset *bs = gtk_selection_model_get_selection(active_selection(fw));
        if (bs) {
            GtkBitsetIter iter{};
            guint pos = 0;
            if (gtk_bitset_iter_init_first(&iter, bs, &pos)) {
                do {
                    auto *fobj = reinterpret_cast<_SpinelFileObj *>(g_list_model_get_item(G_LIST_MODEL(active_selection(fw)), pos));
                    if (fobj) {
                        if (fobj->item) {
                            if (!fobj->item->is_dir) fw->selected_bytes += fobj->item->size;
                        }
                        g_object_unref(fobj);
                    }
                } while (gtk_bitset_iter_next(&iter, &pos));
            }
            gtk_bitset_unref(bs);
        }
    }
    fw->selected_path = fw->selected_paths.empty() ? fs::path{} : fw->selected_paths.front();
}

void show_error_alert(FilesWin *fw, const std::string &title, const std::string &detail) {
    spinel_show_alert(fw ? fw->win : nullptr, title, detail);
}

template <typename Fn>
void prompt_text_dialog(FilesWin *fw,
                        const std::string &title,
                        const std::string &initial_val,
                        const std::string &ok_label,
                        Fn on_submit) {
    GtkWindow *dlg = GTK_WINDOW(gtk_window_new());
    gtk_window_set_title(dlg, title.c_str());
    gtk_window_set_transient_for(dlg, fw->win);
    gtk_window_set_modal(dlg, TRUE);
    gtk_window_set_default_size(dlg, 380, 120);
    gtk_widget_add_css_class(GTK_WIDGET(dlg), "sf-win");

    GtkWidget *box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 12);
    gtk_widget_set_margin_top(box, 16);
    gtk_widget_set_margin_bottom(box, 16);
    gtk_widget_set_margin_start(box, 16);
    gtk_widget_set_margin_end(box, 16);

    GtkWidget *entry = gtk_entry_new();
    gtk_widget_add_css_class(entry, "sf-entry");
    gtk_editable_set_text(GTK_EDITABLE(entry), initial_val.c_str());
    gtk_box_append(GTK_BOX(box), entry);

    GtkWidget *btns = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
    gtk_widget_set_halign(btns, GTK_ALIGN_END);
    GtkWidget *cancel_btn = gtk_button_new_with_label("取消");
    gtk_widget_add_css_class(cancel_btn, "sf-tool-btn");
    GtkWidget *ok_btn = gtk_button_new_with_label(ok_label.c_str());
    gtk_widget_add_css_class(ok_btn, "sf-tool-btn");
    gtk_widget_add_css_class(ok_btn, "is-on");
    gtk_box_append(GTK_BOX(btns), cancel_btn);
    gtk_box_append(GTK_BOX(btns), ok_btn);
    gtk_box_append(GTK_BOX(box), btns);

    gtk_window_set_child(dlg, box);

    struct PromptCtx {
        FilesWin *fw;
        GtkWindow *dlg;
        GtkWidget *entry;
        Fn cb;
    };
    auto *ctx = new PromptCtx{fw, dlg, entry, on_submit};

    g_signal_connect(cancel_btn, "clicked", G_CALLBACK(+[](GtkButton *, gpointer d) {
        gtk_window_close(static_cast<PromptCtx *>(d)->dlg);
    }), ctx);
    auto accept_cb = +[](GtkWidget *, gpointer d) {
        auto *c = static_cast<PromptCtx *>(d);
        std::string text = trim_copy(gtk_editable_get_text(GTK_EDITABLE(c->entry)));
        gtk_window_close(c->dlg);
        if (!text.empty()) c->cb(text);
    };
    g_signal_connect(ok_btn, "clicked", G_CALLBACK(accept_cb), ctx);
    g_signal_connect(entry, "activate", G_CALLBACK(accept_cb), ctx);
    g_signal_connect(dlg, "destroy", G_CALLBACK(+[](GtkWidget *, gpointer d) {
        delete static_cast<PromptCtx *>(d);
    }), ctx);

    gtk_window_present(dlg);
    gtk_widget_grab_focus(entry);
}

void do_create_folder(FilesWin *fw) {
    prompt_text_dialog(fw, "新建文件夹", "新建文件夹", "创建", [fw](const std::string &name) {
        if (name.find('/') != std::string::npos || name == "." || name == "..") {
            show_error_alert(fw, "名称无效", "文件名不能包含 / 字符。");
            return;
        }
        std::error_code ec;
        fs::path target = fw->current_dir / name;
        if (!fs::create_directory(target, ec)) {
            show_error_alert(fw, "创建文件夹失败", ec ? ec.message() : "目录已存在或权限不足。");
            return;
        }
        fw->selected_path = target;
        refresh_current_dir(fw);
    });
}

void do_create_file(FilesWin *fw) {
    prompt_text_dialog(fw, "新建空白文件", "untitled.txt", "创建", [fw](const std::string &name) {
        if (name.find('/') != std::string::npos || name == "." || name == "..") {
            show_error_alert(fw, "名称无效", "文件名不能包含 / 字符。");
            return;
        }
        fs::path target = fw->current_dir / name;
        std::error_code ec;
        if (fs::exists(target, ec)) {
            show_error_alert(fw, "创建失败", "同名文件已存在。");
            return;
        }
        std::ofstream ofs(target);
        if (!ofs.is_open()) {
            show_error_alert(fw, "创建失败", "无法写入当前目录。");
            return;
        }
        fw->selected_path = target;
        refresh_current_dir(fw);
    });
}

void do_rename_selected(FilesWin *fw) {
    if (fw->selected_path.empty()) return;
    fs::path old_p = fw->selected_path;
    prompt_text_dialog(fw, "重命名", old_p.filename().string(), "确定", [fw, old_p](const std::string &next_name) {
        if (next_name.find('/') != std::string::npos || next_name == "." || next_name == "..") {
            show_error_alert(fw, "名称无效", "文件名不能包含 / 字符。");
            return;
        }
        fs::path next_p = old_p.parent_path() / next_name;
        if (next_p == old_p) return;
        std::error_code ec;
        if (fs::exists(next_p, ec)) {
            show_error_alert(fw, "重命名失败", "目标名称已存在。");
            return;
        }
        fs::rename(old_p, next_p, ec);
        if (ec) {
            show_error_alert(fw, "重命名失败", ec.message());
            return;
        }
        fw->selected_path = next_p;
        refresh_current_dir(fw);
    });
}

void perform_transfer_to_dir(FilesWin *fw,
                             std::vector<fs::path> sources,
                             fs::path target_dir,
                             bool copy_mode,
                             ClipboardFiles clipboard_files = {}) {
    if (!fw || sources.empty() || target_dir.empty()) return;
    if (fw->status_label) {
        gtk_label_set_text(GTK_LABEL(fw->status_label),
                           copy_mode ? "正在复制文件..." : "正在移动文件...");
    }
    auto alive = fw->alive;
    const bool started = start_files_transfer(fw->app, fw->win, std::move(sources), target_dir, copy_mode,
        [fw, alive, target_dir, copy_mode, clipboard_files](const TransferResult &result) {
            if (auto *display = gdk_display_get_default())
                finish_clipboard_cut(gdk_display_get_clipboard(display), clipboard_files, result.ok);
            if (!alive->load()) return;
            if (!result.results.empty() && fw->current_dir == target_dir) fw->pending_select = result.results.back();
            refresh_current_dir(fw);
            if (fw->split.visible) refresh_split_pane(fw);
            std::string label;
            if (result.cancelled) label = result.results.empty() ? "传输已取消。" : "已取消传输，已完成的 " + std::to_string(result.results.size()) + " 项已保留。";
            else if (!result.ok) label = "文件传输未完成。";
            else label = result.results.empty() ? "未变更（源目录与目标目录相同）"
                : std::string(copy_mode ? "已复制 " : "已移动 ") + std::to_string(result.results.size()) + " 项到 " + target_dir.filename().string();
            if (fw->status_label) gtk_label_set_text(GTK_LABEL(fw->status_label), label.c_str());
        });
    if (!started && fw->status_label) gtk_label_set_text(GTK_LABEL(fw->status_label), "已有文件传输正在进行，请等待完成后重试。");
}

void do_paste(FilesWin *fw) {
    if (!fw || fw->paste_cancel || is_computer_home(fw->current_dir)) return;
    const auto target_dir = fw->current_dir;
    auto alive = fw->alive;
    fw->paste_cancel = g_cancellable_new();
    read_files_clipboard(gtk_widget_get_clipboard(GTK_WIDGET(fw->win)), fw->paste_cancel,
        [fw, alive, target_dir](ClipboardFiles files, std::string error) {
            if (!alive->load()) return;
            g_clear_object(&fw->paste_cancel);
            if (!error.empty()) {
                append_app_log("[Files Clipboard] read failed: " + error);
                if (fw->status_label) gtk_label_set_text(GTK_LABEL(fw->status_label), "无法读取文件剪贴板，请重新复制文件后重试。");
                return;
            }
            const bool copy_mode = !files.cut;
            auto paths = files.paths;
            perform_transfer_to_dir(fw, std::move(paths), target_dir, copy_mode, std::move(files));
        });
}

void do_copy_files(FilesWin *fw, const std::vector<fs::path> &paths, bool cut) {
    if (paths.empty()) return;
    const bool ok = set_files_clipboard(gtk_widget_get_clipboard(GTK_WIDGET(fw->win)), paths, cut);
    if (fw->status_label) {
        const std::string message = ok ? std::string(cut ? "已剪切 " : "已复制 ") +
            std::to_string(paths.size()) + " 项到剪贴板" : "无法写入系统剪贴板，请重试。";
        gtk_label_set_text(GTK_LABEL(fw->status_label), message.c_str());
    }
}

fs::path trash_root_dir() { return fs::path(home_dir()) / ".local/share/Trash"; }
fs::path trash_files_dir() { return trash_root_dir() / "files"; }
fs::path trash_info_dir() { return trash_root_dir() / "info"; }

bool is_in_trash_dir(const fs::path &dir) {
    fs::path tf = trash_files_dir();
    std::string ds = dir.string();
    std::string tfs = tf.string();
    return ds == tfs || ds.rfind(tfs + "/", 0) == 0;
}

bool trash_has_items() {
    std::error_code ec;
    fs::path tf = trash_files_dir();
    if (!fs::is_directory(tf, ec)) return false;
    for (const auto &e : fs::directory_iterator(tf, fs::directory_options::skip_permission_denied, ec)) {
        (void)e;
        return true;
    }
    return false;
}

void do_restore_from_trash(FilesWin *fw, const std::vector<fs::path> &trashed_items) {
    if (!fw || trashed_items.empty()) return;
    fs::path last_target;
    for (const auto &trashed_item : trashed_items) {
        if (trashed_item.empty()) continue;
        std::error_code ec;
        fs::path info_file = trash_info_dir() / (trashed_item.filename().string() + ".trashinfo");
        fs::path target;
        if (fs::is_regular_file(info_file, ec)) {
            std::ifstream ifs(info_file);
            std::string line;
            while (std::getline(ifs, line)) {
                line = trim_copy(line);
                if (line.rfind("Path=", 0) == 0) {
                    std::string raw = line.substr(5);
                    g_autofree char *unescaped = g_uri_unescape_string(raw.c_str(), nullptr);
                    std::string decoded = (unescaped && *unescaped) ? std::string(unescaped) : raw;
                    fs::path parsed(decoded);
                    target = parsed.is_absolute() ? parsed : (trash_root_dir() / parsed);
                    break;
                }
            }
        }
        if (target.empty()) {
            target = fs::path(home_dir()) / "Desktop" / trashed_item.filename();
        }
        std::string error;
        if (!restore_trashed_path(trashed_item, target, error)) {
            show_error_alert(fw, "还原失败", error);
            refresh_current_dir(fw);
            return;
        }
        std::error_code rm_ec;
        fs::remove(info_file, rm_ec);
        last_target = target;
    }
    fw->selected_path.clear();
    fw->selected_paths.clear();
    refresh_current_dir(fw);
    if (fw->status_label && !last_target.empty()) {
        std::string msg = (trashed_items.size() > 1)
            ? ("已批量还原 " + std::to_string(trashed_items.size()) + " 项")
            : ("已还原到: " + last_target.string());
        gtk_label_set_text(GTK_LABEL(fw->status_label), msg.c_str());
    }
}

void do_empty_trash(FilesWin *fw) {
    if (!fw) return;
    if (!trash_has_items()) {
        if (fw->status_label) gtk_label_set_text(GTK_LABEL(fw->status_label), "回收站已经是空的");
        return;
    }
    spinel_show_confirm(
        fw->win,
        "确认清空回收站吗？",
        "清空后将永久删除回收站内的全部文件（含已挂载分区回收站），无法恢复。",
        "清空回收站",
        SpinelDialogTone::Danger,
        [fw](bool confirmed) {
            if (!confirmed) return;

            std::string out;
            int rc = 1;
            if (has_executable("gio")) {
                run_argv_capture({"gio", "trash", "--empty"}, out, rc);
            }
            std::error_code ec;
            for (const fs::path &dir : {trash_files_dir(), trash_info_dir(), trash_root_dir() / "expunged"}) {
                if (!fs::is_directory(dir, ec)) continue;
                for (const auto &entry : fs::directory_iterator(dir, ec)) {
                    fs::remove_all(entry.path(), ec);
                }
            }
            fw->selected_path.clear();
            refresh_current_dir(fw);
        },
        "user-trash-symbolic");
}

void do_delete_selected(FilesWin *fw, bool permanent) {
    std::vector<fs::path> targets = get_selected_paths(fw);
    if (targets.empty() && !fw->selected_path.empty()) {
        targets.push_back(fw->selected_path);
    }
    if (targets.empty()) return;

    permanent = permanent || is_in_trash_dir(fw->current_dir);
    if (!permanent && has_executable("gio")) {
        std::vector<std::string> argv = {"gio", "trash"};
        for (const auto &t : targets) argv.push_back(t.string());
        std::string out;
        int rc = 1;
        if (run_argv_capture(argv, out, rc) && rc == 0) {
            fw->selected_path.clear();
            fw->selected_paths.clear();
            refresh_current_dir(fw);
            return;
        }
    }

    std::string prompt = (targets.size() > 1)
        ? ("确认永久删除选中的 " + std::to_string(targets.size()) + " 个项目吗？")
        : ("确认永久删除 \"" + targets.front().filename().string() + "\" 吗？");
    spinel_show_confirm(
        fw->win,
        prompt,
        "永久删除后无法从回收站恢复。",
        "永久删除",
        SpinelDialogTone::Danger,
        [fw, targets = std::move(targets)](bool confirmed) {
            if (!confirmed) return;
            std::string first_err;
            for (const auto &target : targets) {
                std::error_code ec;
                fs::remove_all(target, ec);
                if (!ec && target.parent_path() == trash_files_dir()) {
                    std::error_code iec;
                    fs::remove(trash_info_dir() / (target.filename().string() + ".trashinfo"), iec);
                }
                if (ec && first_err.empty()) first_err = ec.message();
            }
            if (!first_err.empty()) {
                show_error_alert(fw, "部分或全部删除失败", first_err);
            }
            fw->selected_path.clear();
            fw->selected_paths.clear();
            refresh_current_dir(fw);
        });
}

bool run_with_wine(FilesWin *fw, const fs::path &path) {
    launch_files_windows_target(fw->win, GTK_LABEL(fw->status_label), path);
    return true;
}

void open_item_action(FilesWin *fw, const fs::path &path, bool choose_app = false) {
    open_files_item_action(fw->app, fw->win, GTK_LABEL(fw->status_label), path, choose_app,
                           [fw](const fs::path &dir) { navigate_to(fw, dir, true); });
}

void toggle_exec_permission(FilesWin *fw, const fs::path &p, bool enable_exec) {
    std::error_code ec;
    auto st = fs::symlink_status(p, ec);
    if (ec) {
        show_error_alert(fw, "修改权限失败", ec.message());
        return;
    }
    auto perms = st.permissions();
    auto next = enable_exec
        ? (perms | fs::perms::owner_exec | fs::perms::group_exec)
        : (perms & ~(fs::perms::owner_exec | fs::perms::group_exec | fs::perms::others_exec));
    fs::permissions(p, next, ec);
    if (ec) {
        show_error_alert(fw, "修改权限失败", ec.message());
        return;
    }
    fw->pending_select = p;
    refresh_current_dir(fw);
}

void refresh_current_dir(FilesWin *fw);

void run_archive_task(FilesWin *fw,
                      const std::string &status_msg,
                      const std::vector<std::string> &argv,
                      const fs::path &select_after) {
    if (fw->status_label) gtk_label_set_text(GTK_LABEL(fw->status_label), status_msg.c_str());
    auto alive = fw->alive;
    spinel::process::Options options;
    options.argv = argv;
    options.timeout_ms = 0;
    options.own_process_group = true;
    options.keep_output_tail = true;
    options.output_limit = 512 * 1024;
    options.application = fw->app ? G_APPLICATION(fw->app) : nullptr;
    GError *spawn_error = nullptr;
    if (!spinel::process::start(
            options,
            {},
            [fw, alive, select_after](spinel::process::Result res) {
                if (!alive->load()) return;
                if (res.ok()) {
                    fw->pending_select = select_after;
                    refresh_current_dir(fw);
                } else {
                    if (fw->status_label) gtk_label_set_text(GTK_LABEL(fw->status_label), "归档操作失败");
                    std::string detail = !res.err.empty() ? res.err : (!res.out.empty() ? res.out : res.message);
                    show_error_alert(fw, "压缩 / 解压失败",
                                     detail.empty() ? "请检查文件权限或格式是否完整。" : detail);
                }
            },
            &spawn_error)) {
        std::string err = (spawn_error && spawn_error->message) ? spawn_error->message : "无法启动归档进程。";
        g_clear_error(&spawn_error);
        if (fw->status_label) gtk_label_set_text(GTK_LABEL(fw->status_label), "归档操作失败");
        show_error_alert(fw, "压缩 / 解压失败", err);
    }
}

void do_extract_archive(FilesWin *fw, const fs::path &archive, bool into_subdir) {
    if (!has_executable("bsdtar")) {
        show_error_alert(fw, "无法解压", "未找到 bsdtar 命令。");
        return;
    }
    fs::path dest = archive.parent_path();
    fs::path select_target = archive;
    if (into_subdir) {
        dest = archive.parent_path() / strip_archive_ext(archive.filename().string());
        std::error_code ec;
        fs::create_directories(dest, ec);
        if (ec) {
            show_error_alert(fw, "创建解压目录失败", ec.message());
            return;
        }
        select_target = dest;
    }
    run_archive_task(
        fw,
        "正在解压: " + archive.filename().string() + " ...",
        {"sh", "-c",
         "ERR=$(mktemp); "
         "bsdtar -xf \"$1\" -C \"$2\" 2>\"$ERR\" || "
         "(command -v 7z >/dev/null 2>&1 && 7z x -y -o\"$2\" \"$1\") || "
         "{ cat \"$ERR\"; rm -f \"$ERR\"; exit 1; }; "
         "rm -f \"$ERR\"",
         "_", archive.string(), dest.string()},
        select_target
    );
}

void do_compress_zip(FilesWin *fw, const std::vector<fs::path> &targets) {
    if (targets.empty()) return;
    if (!has_executable("bsdtar")) {
        show_error_alert(fw, "无法压缩", "未找到 bsdtar 命令。");
        return;
    }
    std::error_code ec;
    fs::path parent = targets.front().parent_path();
    std::string base;
    if (targets.size() == 1) {
        base = fs::is_directory(targets.front(), ec)
            ? targets.front().filename().string()
            : targets.front().stem().string();
    } else {
        std::string p_name = parent.filename().string();
        base = (!p_name.empty() ? p_name : "archive") + " (" + std::to_string(targets.size()) + "项)";
    }
    if (base.empty()) base = "archive";
    fs::path out_zip = parent / (base + ".zip");
    int idx = 2;
    while (fs::exists(out_zip, ec) && idx < 100) {
        out_zip = parent / (base + " (" + std::to_string(idx++) + ").zip");
    }
    std::vector<std::string> argv = {"bsdtar", "-a", "-cf", out_zip.string(), "-C", parent.string(), "--"};
    for (const auto &t : targets) {
        argv.push_back(t.filename().string());
    }
    run_archive_task(fw, "正在压缩: " + out_zip.filename().string() + " ...", argv, out_zip);
}

void show_properties(FilesWin *fw, const fs::path &p) {
    spinel::files::show_file_properties(fw->app, fw->win, p);
}

void close_quick_look_win(FilesWin *fw) {
    if (!fw) return;
    close_quick_look(fw->quick_look);
}

void open_quick_look_win(FilesWin *fw, const fs::path &p) {
    if (!fw) return;
    open_quick_look(fw->quick_look, fw->win, GTK_LABEL(fw->status_label), p,
                    [fw](const fs::path &target) { open_item_action(fw, target); });
}

void send_files_to_phone(FilesWin *fw, const std::vector<fs::path> &paths) {
    std::error_code ec;
    std::string payload = "drop:share";
    int count = 0;
    for (const auto &p : paths) {
        if (fs::exists(p, ec) && fs::is_regular_file(p, ec)) {
            payload += "\npath=" + p.string();
            ++count;
        }
    }
    if (count == 0) {
        if (fw && fw->status_label) {
            gtk_label_set_text(GTK_LABEL(fw->status_label), "仅支持发送普通文件或图片到手机");
        }
        return;
    }
    std::string webui_bin;
    fs::path exe = fs::read_symlink("/proc/self/exe", ec);
    if (!exe.empty() && fs::exists(exe.parent_path() / "spinel-webui", ec)) {
        webui_bin = (exe.parent_path() / "spinel-webui").string();
    } else if (has_executable("spinel-webui")) {
        webui_bin = "spinel-webui";
    }
    if (webui_bin.empty()) {
        show_error_alert(fw, "无法打开手机快传", "未找到 spinel-webui 组件。");
        return;
    }
    spawn_argv_detached({webui_bin, payload});
    if (fw && fw->status_label) {
        gtk_label_set_text(GTK_LABEL(fw->status_label),
                           ("已发送到手机快传（" + std::to_string(count) + " 个文件）").c_str());
    }
}

void show_context_menu(FilesWin *fw, GtkWidget *anchor, double x, double y, const fs::path &item_path) {
    GtkWidget *pop = gtk_popover_new();
    gtk_widget_set_parent(pop, anchor);
    GdkRectangle rect{static_cast<int>(x), static_cast<int>(y), 1, 1};
    gtk_popover_set_pointing_to(GTK_POPOVER(pop), &rect);
    gtk_popover_set_has_arrow(GTK_POPOVER(pop), FALSE);

    GtkWidget *box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 2);
    gtk_widget_set_margin_top(box, 6);
    gtk_widget_set_margin_bottom(box, 6);
    gtk_widget_set_margin_start(box, 6);
    gtk_widget_set_margin_end(box, 6);

    auto add_btn = [&](const char *label, bool danger, std::function<void()> fn) {
        GtkWidget *b = gtk_button_new_with_label(label);
        gtk_button_set_has_frame(GTK_BUTTON(b), FALSE);
        gtk_widget_set_halign(b, GTK_ALIGN_FILL);
        gtk_widget_add_css_class(b, "sf-menu-item");
        if (danger) gtk_widget_add_css_class(b, "sf-menu-danger");
        if (GtkWidget *lbl = gtk_button_get_child(GTK_BUTTON(b))) {
            gtk_widget_set_halign(lbl, GTK_ALIGN_START);
        }
        auto *heap_fn = new std::function<void()>(std::move(fn));
        g_object_set_data_full(G_OBJECT(b), "sf-cb", heap_fn, +[](gpointer p) {
            delete static_cast<std::function<void()> *>(p);
        });
        g_signal_connect(b, "clicked", G_CALLBACK(+[](GtkButton *btn, gpointer p_pop) {
            gtk_popover_popdown(GTK_POPOVER(p_pop));
            auto *cb = static_cast<std::function<void()> *>(g_object_get_data(G_OBJECT(btn), "sf-cb"));
            if (cb && *cb) (*cb)();
        }), pop);
        gtk_box_append(GTK_BOX(box), b);
    };

    std::vector<fs::path> sel = get_selected_paths(fw);
    if (!item_path.empty() && std::find(sel.begin(), sel.end(), item_path) == sel.end()) {
        sel = {item_path};
    }

    if (is_computer_home(fw->current_dir)) {
        add_btn("刷新驱动器与空间", false, [fw]() { refresh_current_dir(fw); });
        add_btn("打开用户主目录", false, [fw]() { navigate_to(fw, fs::path(home_dir()), true); });
        add_btn("在此打开终端", false, []() { open_terminal_at(fs::path(home_dir())); });
    } else if (is_in_trash_dir(fw->current_dir)) {
        if (sel.size() > 1) {
            std::string n_str = std::to_string(sel.size());
            add_btn(("还原选中的 " + n_str + " 项到原位置").c_str(), false, [fw, sel]() { do_restore_from_trash(fw, sel); });
            add_btn(("永久删除 " + n_str + " 项 (Delete)").c_str(), true, [fw]() { do_delete_selected(fw, true); });
        } else if (!item_path.empty()) {
            fw->selected_path = item_path;
            add_btn("还原到原位置", false, [fw, item_path]() { do_restore_from_trash(fw, {item_path}); });
            add_btn("属性", false, [fw, item_path]() { show_properties(fw, item_path); });
            add_btn("永久删除 (Delete)", true, [fw]() { do_delete_selected(fw, true); });
        } else {
            add_btn("清空回收站", true, [fw]() { do_empty_trash(fw); });
            add_btn("刷新", false, [fw]() { refresh_current_dir(fw); });
        }
    } else if (sel.size() > 1) {
        std::string n_str = std::to_string(sel.size());
        std::error_code ec_sel;
        int reg_cnt = 0;
        for (const auto &p : sel) {
            if (fs::exists(p, ec_sel) && fs::is_regular_file(p, ec_sel)) ++reg_cnt;
        }
        if (reg_cnt > 0) {
            std::string lbl = "发送到手机… (" + std::to_string(reg_cnt) + " 个文件)";
            add_btn(lbl.c_str(), false, [fw, sel]() { send_files_to_phone(fw, sel); });
        }
        if (fw->split.visible && !fw->split.dir.empty()) {
            add_btn(("复制到右侧窗格 (" + n_str + " 项)").c_str(), false, [fw, sel]() {
                perform_transfer_to_dir(fw, sel, fw->split.dir, true);
            });
            add_btn(("移动到右侧窗格 (" + n_str + " 项)").c_str(), false, [fw, sel]() {
                perform_transfer_to_dir(fw, sel, fw->split.dir, false);
            });
        }
        add_btn(("压缩这 " + n_str + " 项为 .zip").c_str(), false, [fw, sel]() { do_compress_zip(fw, sel); });
        add_btn(("复制选中的 " + n_str + " 项 (Ctrl+C)").c_str(), false, [fw, sel]() {
            do_copy_files(fw, sel, false);
        });
        add_btn(("剪切选中的 " + n_str + " 项 (Ctrl+X)").c_str(), false, [fw, sel]() {
            do_copy_files(fw, sel, true);
        });
        add_btn(("移至回收站 " + n_str + " 项 (Delete)").c_str(), true, [fw]() { do_delete_selected(fw, false); });
    } else if (!item_path.empty()) {
        fw->selected_path = item_path;
        std::error_code ec;
        bool is_dir = fs::is_directory(item_path, ec);
        bool is_windows_exe = is_windows_executable(item_path);
        bool is_appimg = !is_dir && is_appimage_file(item_path);
        LinuxPackageKind pkg_kind = detect_linux_package_kind(item_path);
        bool is_exec_file = !is_dir && !is_windows_exe && (::access(item_path.c_str(), X_OK) == 0);
        if (is_windows_exe) {
            add_btn("运行 Windows 程序", false, [fw, item_path]() { run_with_wine(fw, item_path); });
            add_btn("兼容设置…", false, [fw, item_path]() { show_windows_runtime_dialog(fw->win, item_path); });
        } else if (pkg_kind != LinuxPackageKind::None) {
            const char *lbl = (pkg_kind == LinuxPackageKind::Deb) ? "安装到兼容容器 (.deb)" : "安装到兼容容器 (.rpm)";
            add_btn(lbl, false, [fw, item_path]() { show_linux_pkg_install_window(fw->app, item_path); });
            add_btn("管理已安装 Linux / AppImage 应用…", false, [fw]() { show_linux_pkgs_window(fw->app); });
        } else if (is_appimg) {
            auto managed = find_managed_appimage_by_binary(item_path);
            if (!managed) {
                add_btn("安装到系统应用菜单 (AppImage)…", false, [fw, item_path]() {
                    show_appimage_open_dialog(fw->win, GTK_LABEL(fw->status_label), item_path, [fw]() {
                        refresh_current_dir(fw);
                    });
                });
            } else {
                add_btn("卸载此托管 AppImage", true, [fw, app = *managed]() {
                    spinel_show_confirm(
                        fw->win,
                        "卸载托管 AppImage " + app.name + "？",
                        "将移除托管本体与桌面入口，保留应用个人数据。",
                        "卸载",
                        SpinelDialogTone::Danger,
                        [fw, app](bool ok) {
                            if (!ok) return;
                            std::string err;
                            if (!uninstall_managed_appimage(app, err)) {
                                show_error_alert(fw, "卸载失败", err);
                                return;
                            }
                            notify_shell_desktop_apps_changed();
                            refresh_current_dir(fw);
                        });
                });
            }
            add_btn("仅运行一次 (AppImage)", false, [fw, item_path]() {
                run_appimage_once(GTK_LABEL(fw->status_label), item_path);
            });
            add_btn("管理已安装 Linux / AppImage 应用…", false, [fw]() { show_linux_pkgs_window(fw->app); });
        } else if (is_exec_file) {
            add_btn("执行", false, [fw, item_path]() { execute_file_direct(GTK_LABEL(fw->status_label), item_path); });
            add_btn("在终端中运行", false, [item_path]() { execute_file_in_terminal(item_path, false); });
        } else if (!is_dir && is_script_or_appimage(item_path)) {
            if (to_lower_copy(item_path.extension().string()) == ".sh") {
                add_btn("在终端中运行 (bash)", false, [item_path]() { execute_file_in_terminal(item_path, true); });
            }
            add_btn("设为可执行 (+x)", false, [fw, item_path]() { toggle_exec_permission(fw, item_path, true); });
        }
        if (is_exec_file || (!is_dir && is_script_or_appimage(item_path))) {
            bool registered = fs::exists(user_desktop_entry_path(item_path), ec);
            add_btn(registered ? "更新应用中心快捷方式..." : "添加到应用中心 / 启动器...", false,
                    [fw, item_path]() { show_add_to_app_center_dialog(fw->win, GTK_LABEL(fw->status_label), item_path); });
            if (registered) {
                add_btn("从应用中心移除", true, [fw, item_path]() { remove_from_app_center(GTK_LABEL(fw->status_label), item_path); });
            }
        }
        add_btn("打开", false, [fw, item_path]() { open_item_action(fw, item_path); });
        add_btn("快速预览 (Space)", false, [fw, item_path]() { open_quick_look_win(fw, item_path); });
        if (!is_dir) {
            add_btn("打开方式…", false, [fw, item_path]() { open_item_action(fw, item_path, true); });
            if (fs::is_regular_file(item_path, ec)) {
                add_btn("发送到手机…", false, [fw, item_path]() { send_files_to_phone(fw, {item_path}); });
            }
        }
        if (is_dir) {
            add_btn("在新标签页中打开", false, [fw, item_path]() { open_new_tab(fw, item_path); });
            if (fw->split.visible) {
                add_btn("在右侧窗格中打开", false, [fw, item_path]() { navigate_split_pane(fw, item_path, true); });
            }
            add_btn("在此目录打开终端", false, [item_path]() { open_terminal_at(item_path); });
            add_btn("在平行沙箱中打开工作区", false, [fw, item_path]() {
                if (fw && fw->status_label) {
                    gtk_label_set_text(GTK_LABEL(fw->status_label), "正在拉起平行沙箱桌面...");
                }
                auto *path_copy = new fs::path(item_path);
                g_autoptr(GTask) task = g_task_new(nullptr, nullptr, nullptr, nullptr);
                g_task_set_task_data(task, path_copy, +[](gpointer p) { delete static_cast<fs::path *>(p); });
                g_task_run_in_thread(task, +[](GTask *, gpointer, gpointer data, GCancellable *) {
                    const auto &dir = *static_cast<const fs::path *>(data);
                    std::string err;
                    if (launch_in_sandbox({"spinel-terminal"}, dir.string(), err)) {
                        if (has_executable("gdbus")) {
                            spinel::process::Options opts;
                            opts.argv = {
                                "gdbus", "call", "--session",
                                "--dest", "org.spinelos.shell",
                                "--object-path", "/org/spinelos/shell",
                                "--method", "org.gtk.Actions.Activate",
                                "sync-sandbox", format_gtk_action_string_param("show"), "{}"
                            };
                            opts.timeout_ms = 3000;
                            spinel::process::run(opts);
                        }
                    } else {
                        append_app_log("[Files Sandbox] failed: " + err);
                    }
                });
            });
        } else if (is_archive_file(item_path)) {
            add_btn("解压到当前目录", false, [fw, item_path]() { do_extract_archive(fw, item_path, false); });
            add_btn("解压到同名文件夹", false, [fw, item_path]() { do_extract_archive(fw, item_path, true); });
            if (has_executable("file-roller")) {
                add_btn("用归档管理器查看", false, [item_path]() {
                    spawn_argv_detached({"file-roller", item_path.string()});
                });
            }
        }
        if (is_exec_file) {
            add_btn("取消执行权限 (-x)", false, [fw, item_path]() { toggle_exec_permission(fw, item_path, false); });
        }
        if (fw->split.visible && !fw->split.dir.empty()) {
            add_btn("复制到右侧窗格", false, [fw, item_path]() {
                perform_transfer_to_dir(fw, {item_path}, fw->split.dir, true);
            });
            add_btn("移动到右侧窗格", false, [fw, item_path]() {
                perform_transfer_to_dir(fw, {item_path}, fw->split.dir, false);
            });
        }
        add_btn("压缩为 .zip", false, [fw, item_path]() { do_compress_zip(fw, {item_path}); });
        add_btn("复制 (Ctrl+C)", false, [fw, item_path]() {
            do_copy_files(fw, {item_path}, false);
        });
        add_btn("剪切 (Ctrl+X)", false, [fw, item_path]() {
            do_copy_files(fw, {item_path}, true);
        });
        add_btn("重命名 (F2)", false, [fw]() { do_rename_selected(fw); });
        add_btn("复制完整路径", false, [fw, item_path]() {
            if (GdkDisplay *d = gdk_display_get_default()) {
                gdk_clipboard_set_text(gdk_display_get_clipboard(d), item_path.string().c_str());
            }
            if (fw->status_label) {
                gtk_label_set_text(GTK_LABEL(fw->status_label), ("已复制路径: " + item_path.string()).c_str());
            }
        });
        add_btn("属性", false, [fw, item_path]() { show_properties(fw, item_path); });
        add_btn("移至回收站 (Delete)", true, [fw]() { do_delete_selected(fw, false); });
    } else {
        add_btn("新建文件夹", false, [fw]() { do_create_folder(fw); });
        add_btn("新建空白文件", false, [fw]() { do_create_file(fw); });
        if (clipboard_has_files(gtk_widget_get_clipboard(GTK_WIDGET(fw->win)))) {
            add_btn("粘贴到此处 (Ctrl+V)", false, [fw]() { do_paste(fw); });
        }
        add_btn("在这里打开终端", false, [fw]() { open_terminal_at(fw->current_dir); });
        add_btn("刷新", false, [fw]() { refresh_current_dir(fw); });
    }

    gtk_popover_set_child(GTK_POPOVER(pop), box);
    g_signal_connect(pop, "closed", G_CALLBACK(+[](GtkPopover *p, gpointer) {
        gtk_widget_unparent(GTK_WIDGET(p));
    }), nullptr);
    gtk_popover_popup(GTK_POPOVER(pop));
}

template <typename DestFn>
void attach_dir_drop_target(GtkWidget *target_widget, FilesWin *fw, DestFn dest_fn) {
    auto *fn_ptr = new std::function<fs::path()>(std::move(dest_fn));
    g_object_set_data_full(G_OBJECT(target_widget), "sf-drop-dest-fn", fn_ptr, +[](gpointer p) {
        delete static_cast<std::function<fs::path()> *>(p);
    });

    GtkDropTarget *drop = gtk_drop_target_new(G_TYPE_STRING,
                                              static_cast<GdkDragAction>(GDK_ACTION_MOVE | GDK_ACTION_COPY));
    auto decide_action = +[](GtkDropTarget *t, double, double, gpointer) -> GdkDragAction {
        GtkWidget *w = gtk_event_controller_get_widget(GTK_EVENT_CONTROLLER(t));
        auto *fn = static_cast<std::function<fs::path()> *>(g_object_get_data(G_OBJECT(w), "sf-drop-dest-fn"));
        std::error_code ec;
        fs::path dest = fn ? (*fn)() : fs::path{};
        if (dest.empty() || !fs::is_directory(dest, ec) || is_in_trash_dir(dest)) {
            gtk_widget_remove_css_class(w, "sf-drop-hover");
            return static_cast<GdkDragAction>(0);
        }
        gtk_widget_add_css_class(w, "sf-drop-hover");
        GdkDrop *gd = gtk_drop_target_get_current_drop(t);
        GdkDragAction req = gd ? gdk_drop_get_actions(gd) : GDK_ACTION_MOVE;
        return (req == GDK_ACTION_COPY) ? GDK_ACTION_COPY : GDK_ACTION_MOVE;
    };
    g_signal_connect(drop, "enter", G_CALLBACK(decide_action), nullptr);
    g_signal_connect(drop, "motion", G_CALLBACK(decide_action), nullptr);
    g_signal_connect(drop, "leave", G_CALLBACK(+[](GtkDropTarget *t, gpointer) {
        gtk_widget_remove_css_class(gtk_event_controller_get_widget(GTK_EVENT_CONTROLLER(t)), "sf-drop-hover");
    }), nullptr);
    g_signal_connect(drop, "drop", G_CALLBACK(+[](GtkDropTarget *t, const GValue *val, double, double, gpointer d) -> gboolean {
        GtkWidget *w = gtk_event_controller_get_widget(GTK_EVENT_CONTROLLER(t));
        gtk_widget_remove_css_class(w, "sf-drop-hover");
        if (!val || !G_VALUE_HOLDS_STRING(val)) return FALSE;
        auto *win = static_cast<FilesWin *>(d);
        auto *fn = static_cast<std::function<fs::path()> *>(g_object_get_data(G_OBJECT(w), "sf-drop-dest-fn"));
        fs::path dest = fn ? (*fn)() : fs::path{};
        std::error_code ec;
        if (dest.empty() || !fs::is_directory(dest, ec) || is_in_trash_dir(dest)) return FALSE;
        const char *raw = g_value_get_string(val);
        auto sources = decode_drag_paths(raw ? raw : "");
        if (sources.empty()) return FALSE;
        GdkDrop *gd = gtk_drop_target_get_current_drop(t);
        bool copy_mode = gd && (gdk_drop_get_actions(gd) == GDK_ACTION_COPY);
        perform_transfer_to_dir(win, std::move(sources), std::move(dest), copy_mode);
        return TRUE;
    }), fw);
    gtk_widget_add_controller(target_widget, GTK_EVENT_CONTROLLER(drop));
}

void rebuild_sidebar(FilesWin *fw) {
    clear_box_children(fw->places_box);
    clear_box_children(fw->drives_box);
    if (fw->network_box) clear_box_children(fw->network_box);

    fs::path home(home_dir());
    std::error_code init_ec;
    fs::create_directories(trash_files_dir(), init_ec);
    fs::create_directories(trash_info_dir(), init_ec);
    struct PlaceDef { const char *name; fs::path path; const char *icon; };
    std::vector<PlaceDef> places = {
        {"此电脑", computer_home_path(), "computer-symbolic"},
        {"主目录", home, "user-home-symbolic"},
        {"桌面", home / "Desktop", "user-desktop-symbolic"},
        {"下载", home / "Downloads", "folder-download-symbolic"},
        {"文档", home / "Documents", "folder-documents-symbolic"},
        {"图片", home / "Pictures", "folder-pictures-symbolic"},
        {"回收站", trash_files_dir(), trash_has_items() ? "user-trash-full-symbolic" : "user-trash-symbolic"},
        {"文件系统根目录", fs::path("/"), "drive-harddisk-symbolic"}
    };

    for (const auto &pl : places) {
        std::error_code ec;
        if (!is_computer_home(pl.path) && !fs::exists(pl.path, ec)) continue;
        GtkWidget *btn = gtk_button_new();
        gtk_button_set_has_frame(GTK_BUTTON(btn), FALSE);
        gtk_widget_add_css_class(btn, "sf-nav-btn");
        if (fw->current_dir == pl.path) gtk_widget_add_css_class(btn, "is-active");
        GtkWidget *hb = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
        GtkWidget *ico = gtk_image_new_from_icon_name(pl.icon);
        GtkWidget *lbl = gtk_label_new(pl.name);
        gtk_widget_set_halign(lbl, GTK_ALIGN_START);
        gtk_box_append(GTK_BOX(hb), ico);
        gtk_box_append(GTK_BOX(hb), lbl);
        gtk_button_set_child(GTK_BUTTON(btn), hb);

        auto *p = new fs::path(pl.path);
        g_object_set_data_full(G_OBJECT(btn), "sf-path", p, +[](gpointer x) { delete static_cast<fs::path *>(x); });
        g_signal_connect(btn, "clicked", G_CALLBACK(+[](GtkButton *b, gpointer d) {
            auto *target = static_cast<fs::path *>(g_object_get_data(G_OBJECT(b), "sf-path"));
            if (target) navigate_to(static_cast<FilesWin *>(d), *target, true);
        }), fw);
        GtkGesture *mid = gtk_gesture_click_new();
        gtk_gesture_single_set_button(GTK_GESTURE_SINGLE(mid), 2);
        g_signal_connect(mid, "pressed", G_CALLBACK(+[](GtkGestureClick *g, gint, double, double, gpointer d) {
            GtkWidget *b = gtk_event_controller_get_widget(GTK_EVENT_CONTROLLER(g));
            auto *target = static_cast<fs::path *>(g_object_get_data(G_OBJECT(b), "sf-path"));
            if (target) open_new_tab(static_cast<FilesWin *>(d), *target);
        }), fw);
        gtk_widget_add_controller(btn, GTK_EVENT_CONTROLLER(mid));
        attach_dir_drop_target(btn, fw, [btn]() {
            auto *target = static_cast<fs::path *>(g_object_get_data(G_OBJECT(btn), "sf-path"));
            return target ? *target : fs::path{};
        });
        gtk_box_append(GTK_BOX(fw->places_box), btn);
    }

    auto mounts = scan_external_mounts();
    if (mounts.empty()) {
        GtkWidget *empty = gtk_label_new("暂无外置挂载盘");
        gtk_widget_add_css_class(empty, "sf-muted");
        gtk_widget_set_halign(empty, GTK_ALIGN_START);
        gtk_widget_set_margin_start(empty, 8);
        gtk_box_append(GTK_BOX(fw->drives_box), empty);
    } else {
        for (const auto &m : mounts) {
            GtkWidget *row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 4);
            GtkWidget *btn = gtk_button_new();
            gtk_button_set_has_frame(GTK_BUTTON(btn), FALSE);
            gtk_widget_set_hexpand(btn, TRUE);
            gtk_widget_add_css_class(btn, "sf-nav-btn");
            if (fw->current_dir == m.mount_path) gtk_widget_add_css_class(btn, "is-active");
            GtkWidget *hb = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
            gtk_box_append(GTK_BOX(hb), gtk_image_new_from_icon_name("drive-removable-media-symbolic"));
            GtkWidget *lbl = gtk_label_new(m.label.c_str());
            gtk_label_set_ellipsize(GTK_LABEL(lbl), PANGO_ELLIPSIZE_END);
            gtk_label_set_max_width_chars(GTK_LABEL(lbl), 14);
            gtk_label_set_xalign(GTK_LABEL(lbl), 0.0f);
            gtk_widget_set_hexpand(lbl, TRUE);
            gtk_widget_set_halign(lbl, GTK_ALIGN_FILL);
            gtk_widget_set_tooltip_text(btn, m.mount_path.c_str());
            gtk_box_append(GTK_BOX(hb), lbl);
            gtk_button_set_child(GTK_BUTTON(btn), hb);

            auto *p = new fs::path(m.mount_path);
            g_object_set_data_full(G_OBJECT(btn), "sf-path", p, +[](gpointer x) { delete static_cast<fs::path *>(x); });
            g_signal_connect(btn, "clicked", G_CALLBACK(+[](GtkButton *b, gpointer d) {
                auto *target = static_cast<fs::path *>(g_object_get_data(G_OBJECT(b), "sf-path"));
                if (target) navigate_to(static_cast<FilesWin *>(d), *target, true);
            }), fw);
            attach_dir_drop_target(btn, fw, [btn]() {
                auto *target = static_cast<fs::path *>(g_object_get_data(G_OBJECT(btn), "sf-path"));
                return target ? *target : fs::path{};
            });
            gtk_box_append(GTK_BOX(row), btn);

            if (m.removable) {
                GtkWidget *ej = gtk_button_new_from_icon_name("media-eject-symbolic");
                gtk_button_set_has_frame(GTK_BUTTON(ej), FALSE);
                gtk_widget_set_tooltip_text(ej, "卸载此分区");
                auto *devp = new std::string(m.device);
                g_object_set_data_full(G_OBJECT(ej), "sf-dev", devp, +[](gpointer x) { delete static_cast<std::string *>(x); });
                g_signal_connect(ej, "clicked", G_CALLBACK(+[](GtkButton *b, gpointer d) {
                    auto *win = static_cast<FilesWin *>(d);
                    auto *dev = static_cast<std::string *>(g_object_get_data(G_OBJECT(b), "sf-dev"));
                    if (!dev) return;
                    std::string out;
                    int rc = 1;
                    if (run_argv_capture({"udisksctl", "unmount", "--no-user-interaction", "-b", *dev}, out, rc) && rc == 0) {
                        navigate_to(win, fs::path(home_dir()), true);
                    } else {
                        show_error_alert(win, "卸载失败", out.empty() ? *dev : out);
                    }
                }), fw);
                gtk_box_append(GTK_BOX(row), ej);
            }
            gtk_box_append(GTK_BOX(fw->drives_box), row);
        }
    }

    if (fw->network_box) {
        auto active_net = scan_active_gvfs_mounts();
        std::unordered_map<std::string, GvfsMountInfo> active_by_uri;
        for (const auto &am : active_net) {
            std::string norm = normalize_network_uri(am.uri);
            if (!norm.empty()) active_by_uri[norm] = am;
        }

        auto bookmarks = load_network_bookmarks();
        std::set<std::string> rendered_uris;

        // 1. Active GVFS mounts first (with instant navigate + eject button)
        for (const auto &m : active_net) {
            std::string norm = normalize_network_uri(m.uri);
            if (!norm.empty()) rendered_uris.insert(norm);

            GtkWidget *row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 4);
            GtkWidget *btn = gtk_button_new();
            gtk_button_set_has_frame(GTK_BUTTON(btn), FALSE);
            gtk_widget_set_hexpand(btn, TRUE);
            gtk_widget_add_css_class(btn, "sf-nav-btn");
            if (fw->current_dir == m.mount_path) gtk_widget_add_css_class(btn, "is-active");
            GtkWidget *hb = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
            gtk_box_append(GTK_BOX(hb), gtk_image_new_from_icon_name("folder-remote-symbolic"));
            GtkWidget *lbl = gtk_label_new(m.label.c_str());
            gtk_label_set_ellipsize(GTK_LABEL(lbl), PANGO_ELLIPSIZE_END);
            gtk_label_set_max_width_chars(GTK_LABEL(lbl), 14);
            gtk_label_set_xalign(GTK_LABEL(lbl), 0.0f);
            gtk_widget_set_hexpand(lbl, TRUE);
            gtk_widget_set_tooltip_text(btn, (m.uri + "\n" + m.mount_path.string()).c_str());
            gtk_box_append(GTK_BOX(hb), lbl);
            gtk_button_set_child(GTK_BUTTON(btn), hb);

            auto *p = new fs::path(m.mount_path);
            g_object_set_data_full(G_OBJECT(btn), "sf-path", p, +[](gpointer x) { delete static_cast<fs::path *>(x); });
            g_signal_connect(btn, "clicked", G_CALLBACK(+[](GtkButton *b, gpointer d) {
                auto *target = static_cast<fs::path *>(g_object_get_data(G_OBJECT(b), "sf-path"));
                if (target) navigate_to(static_cast<FilesWin *>(d), *target, true);
            }), fw);
            attach_dir_drop_target(btn, fw, [btn]() {
                auto *target = static_cast<fs::path *>(g_object_get_data(G_OBJECT(btn), "sf-path"));
                return target ? *target : fs::path{};
            });
            gtk_box_append(GTK_BOX(row), btn);

            GtkWidget *ej = gtk_button_new_from_icon_name("media-eject-symbolic");
            gtk_button_set_has_frame(GTK_BUTTON(ej), FALSE);
            gtk_widget_set_tooltip_text(ej, "断开此网络挂载");
            auto *urip = new std::string(m.uri);
            g_object_set_data_full(G_OBJECT(ej), "sf-uri", urip, +[](gpointer x) { delete static_cast<std::string *>(x); });
            g_signal_connect(ej, "clicked", G_CALLBACK(+[](GtkButton *b, gpointer d) {
                auto *win = static_cast<FilesWin *>(d);
                auto *u = static_cast<std::string *>(g_object_get_data(G_OBJECT(b), "sf-uri"));
                if (!u) return;
                auto alive = win->alive;
                unmount_network_uri_async(win->win, GTK_LABEL(win->status_label), *u, [win, alive]() {
                    if (!alive->load()) return;
                    if (!fs::exists(win->current_dir)) navigate_to(win, fs::path(home_dir()), true);
                    else rebuild_sidebar(win);
                });
            }), fw);
            gtk_box_append(GTK_BOX(row), ej);
            gtk_box_append(GTK_BOX(fw->network_box), row);
        }

        // 2. Saved bookmarks that are not yet mounted
        for (const auto &bm : bookmarks) {
            if (rendered_uris.count(bm.uri)) continue;
            GtkWidget *row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 4);
            GtkWidget *btn = gtk_button_new();
            gtk_button_set_has_frame(GTK_BUTTON(btn), FALSE);
            gtk_widget_set_hexpand(btn, TRUE);
            gtk_widget_add_css_class(btn, "sf-nav-btn");
            GtkWidget *hb = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
            gtk_box_append(GTK_BOX(hb), gtk_image_new_from_icon_name("network-server-symbolic"));
            GtkWidget *lbl = gtk_label_new(bm.label.c_str());
            gtk_label_set_ellipsize(GTK_LABEL(lbl), PANGO_ELLIPSIZE_END);
            gtk_label_set_max_width_chars(GTK_LABEL(lbl), 14);
            gtk_label_set_xalign(GTK_LABEL(lbl), 0.0f);
            gtk_widget_set_hexpand(lbl, TRUE);
            gtk_widget_set_tooltip_text(btn, (bm.uri + "（点击连接）").c_str());
            gtk_box_append(GTK_BOX(hb), lbl);
            gtk_button_set_child(GTK_BUTTON(btn), hb);

            auto *urip = new std::string(bm.uri);
            g_object_set_data_full(G_OBJECT(btn), "sf-uri", urip, +[](gpointer x) { delete static_cast<std::string *>(x); });
            g_signal_connect(btn, "clicked", G_CALLBACK(+[](GtkButton *b, gpointer d) {
                auto *win = static_cast<FilesWin *>(d);
                auto *u = static_cast<std::string *>(g_object_get_data(G_OBJECT(b), "sf-uri"));
                if (!u) return;
                auto alive = win->alive;
                mount_network_uri_async(win->win, GTK_LABEL(win->status_label), *u, "", "", true,
                    [win, alive](const fs::path &mp) {
                        if (!alive->load()) return;
                        navigate_to(win, mp, true);
                    });
            }), fw);
            gtk_box_append(GTK_BOX(row), btn);

            GtkWidget *rm = gtk_button_new_from_icon_name("window-close-symbolic");
            gtk_button_set_has_frame(GTK_BUTTON(rm), FALSE);
            gtk_widget_set_tooltip_text(rm, "移除此网络书签");
            auto *rm_uri = new std::string(bm.uri);
            g_object_set_data_full(G_OBJECT(rm), "sf-uri", rm_uri, +[](gpointer x) { delete static_cast<std::string *>(x); });
            g_signal_connect(rm, "clicked", G_CALLBACK(+[](GtkButton *b, gpointer d) {
                auto *win = static_cast<FilesWin *>(d);
                auto *u = static_cast<std::string *>(g_object_get_data(G_OBJECT(b), "sf-uri"));
                if (!u) return;
                remove_network_bookmark(*u);
                rebuild_sidebar(win);
            }), fw);
            gtk_box_append(GTK_BOX(row), rm);
            gtk_box_append(GTK_BOX(fw->network_box), row);
        }

        // 3. Connect to Server action button
        GtkWidget *conn_btn = gtk_button_new();
        gtk_button_set_has_frame(GTK_BUTTON(conn_btn), FALSE);
        gtk_widget_add_css_class(conn_btn, "sf-nav-btn");
        GtkWidget *chb = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
        gtk_box_append(GTK_BOX(chb), gtk_image_new_from_icon_name("list-add-symbolic"));
        GtkWidget *clbl = gtk_label_new("连接服务器 (SMB/SFTP)");
        gtk_label_set_ellipsize(GTK_LABEL(clbl), PANGO_ELLIPSIZE_END);
        gtk_label_set_xalign(GTK_LABEL(clbl), 0.0f);
        gtk_box_append(GTK_BOX(chb), clbl);
        gtk_button_set_child(GTK_BUTTON(conn_btn), chb);
        g_signal_connect(conn_btn, "clicked", G_CALLBACK(+[](GtkButton *, gpointer d) {
            auto *win = static_cast<FilesWin *>(d);
            auto alive = win->alive;
            show_connect_server_dialog(
                win->win,
                GTK_LABEL(win->status_label),
                "",
                [win, alive](const fs::path &mp) {
                    if (!alive->load()) return;
                    navigate_to(win, mp, true);
                },
                [win, alive]() {
                    if (alive->load()) rebuild_sidebar(win);
                });
        }), fw);
        gtk_box_append(GTK_BOX(fw->network_box), conn_btn);
    }
}

void rebuild_breadcrumbs(FilesWin *fw) {
    clear_box_children(fw->crumb_box);
    if (is_computer_home(fw->current_dir)) {
        GtkWidget *b = gtk_button_new_with_label("此电脑");
        gtk_widget_add_css_class(b, "sf-crumb-pill");
        g_signal_connect(b, "clicked", G_CALLBACK(+[](GtkButton *, gpointer d) {
            navigate_to(static_cast<FilesWin *>(d), computer_home_path(), false);
        }), fw);
        gtk_box_append(GTK_BOX(fw->crumb_box), b);
        gtk_editable_set_text(GTK_EDITABLE(fw->path_entry), "此电脑");
        return;
    }
    std::vector<fs::path> parts;
    fs::path cur = fw->current_dir;
    while (!cur.empty()) {
        parts.push_back(cur);
        fs::path par = cur.parent_path();
        if (par == cur) break;
        cur = par;
    }
    std::reverse(parts.begin(), parts.end());
    for (size_t i = 0; i < parts.size(); ++i) {
        if (i > 0) {
            GtkWidget *sep = gtk_label_new("›");
            gtk_widget_add_css_class(sep, "sf-muted");
            gtk_box_append(GTK_BOX(fw->crumb_box), sep);
        }
        std::string txt = parts[i].filename().string();
        if (txt.empty()) txt = "/";
        GtkWidget *b = gtk_button_new_with_label(txt.c_str());
        gtk_widget_add_css_class(b, "sf-crumb-pill");
        auto *p = new fs::path(parts[i]);
        g_object_set_data_full(G_OBJECT(b), "sf-path", p, +[](gpointer x) { delete static_cast<fs::path *>(x); });
        g_signal_connect(b, "clicked", G_CALLBACK(+[](GtkButton *btn, gpointer d) {
            auto *target = static_cast<fs::path *>(g_object_get_data(G_OBJECT(btn), "sf-path"));
            if (target) navigate_to(static_cast<FilesWin *>(d), *target, true);
        }), fw);
        attach_dir_drop_target(b, fw, [b]() {
            auto *target = static_cast<fs::path *>(g_object_get_data(G_OBJECT(b), "sf-path"));
            return target ? *target : fs::path{};
        });
        gtk_box_append(GTK_BOX(fw->crumb_box), b);
    }
    gtk_editable_set_text(GTK_EDITABLE(fw->path_entry), fw->current_dir.string().c_str());
}

void update_status_bar(FilesWin *fw) {
    std::ostringstream status;
    if (is_computer_home(fw->current_dir)) {
        std::uintmax_t sum_avail = 0;
        std::uintmax_t sum_total = 0;
        for (const auto &v : fw->home_volumes) {
            sum_avail += v.available_bytes;
            sum_total += v.total_bytes;
        }
        status << "此电脑 · " << fw->home_volumes.size() << " 个设备和驱动器";
        if (sum_total > 0) {
            status << " · 总可用 " << format_size(sum_avail) << " / 共 " << format_size(sum_total);
        }
        status << " · 点击卡片即可打开";
        gtk_label_set_text(GTK_LABEL(fw->status_label), status.str().c_str());
        if (fw->btn_restore_trash) gtk_widget_set_visible(fw->btn_restore_trash, FALSE);
        return;
    }
    if (fw->scanning) {
        status << "正在读取目录...";
    } else {
        status << "共 " << fw->visible_count << " 项";
        if (fw->selected_paths.size() > 1) {
            status << " · 已选中 " << fw->selected_paths.size() << " 项 (" << format_size(fw->selected_bytes) << ")";
        } else if (!fw->selected_path.empty()) {
            status << " · 已选: " << fw->selected_path.filename().string();
        }
        status << " · Ctrl+A 全选 · Space 预览 · Ctrl+C/X/V · Delete 回收站";

        std::string cwd_str = fw->current_dir.string();
        std::string key = cwd_str + "|" + std::to_string(fw->selected_paths.size());
        if (!fw->selected_paths.empty()) {
            key += "|" + fw->selected_paths.front().string() + "|" + fw->selected_paths.back().string();
        }
        if (key != fw->last_published_ctx_key) {
            fw->last_published_ctx_key = key;
            std::vector<std::string> sel;
            sel.reserve(std::min<size_t>(fw->selected_paths.size(), 24));
            for (const auto &p : fw->selected_paths) {
                if (sel.size() >= 24) break;
                sel.push_back(p.string());
            }
            spinel::context::write_files_context_snapshot(cwd_str, sel);
        }
    }
    gtk_label_set_text(GTK_LABEL(fw->status_label), status.str().c_str());
    if (fw->btn_restore_trash) {
        bool in_trash = is_in_trash_dir(fw->current_dir);
        gtk_widget_set_visible(fw->btn_restore_trash, in_trash);
        gtk_widget_set_sensitive(fw->btn_restore_trash, in_trash && !fw->selected_paths.empty());
    }
    if (fw->pick_dir_mode && fw->pick_label) {
        std::error_code ec;
        fs::path cand = fw->current_dir;
        if (!fw->selected_path.empty() && fs::is_directory(fw->selected_path, ec)) {
            cand = fw->selected_path;
        }
        std::string txt = "将选择文件夹: " + cand.string();
        gtk_label_set_text(GTK_LABEL(fw->pick_label), txt.c_str());
    }
}

void apply_visible_filter(FilesWin *fw) {
    if (fw->column_mode && !is_computer_home(fw->current_dir)) {
        filter_columns(fw);
        return;
    }
    std::string q = to_lower_copy(trim_copy(gtk_editable_get_text(GTK_EDITABLE(fw->search_entry))));
    std::vector<gpointer> objs;
    objs.reserve(fw->items.size());
    for (const auto &it : fw->items) {
        if (!fw->show_hidden && !it.name.empty() && it.name.front() == '.') continue;
        if (!q.empty() && to_lower_copy(it.name).find(q) == std::string::npos) continue;
        objs.push_back(spinel_file_obj_new(it));
    }

    guint old_n = g_list_model_get_n_items(G_LIST_MODEL(fw->store));
    g_list_store_splice(fw->store, 0, old_n, objs.data(), static_cast<guint>(objs.size()));
    for (gpointer p : objs) g_object_unref(p);  // GListStore owns a ref

    fw->visible_count = objs.size();
    gtk_stack_set_visible_child_name(GTK_STACK(fw->view_stack), fw->grid_mode ? "grid" : "list");

    if (!fw->pending_select.empty()) {
        std::string target_name = fw->pending_select.filename().string();
        for (guint i = 0; i < static_cast<guint>(objs.size()); ++i) {
            auto *fobj = reinterpret_cast<_SpinelFileObj *>(objs[i]);
            if (fobj && fobj->item &&
                (fobj->item->path == fw->pending_select ||
                 (!target_name.empty() && fobj->item->name == target_name))) {
                gtk_selection_model_select_item(GTK_SELECTION_MODEL(fw->selection), i, TRUE);
                sync_selection_cache(fw);
#if GTK_CHECK_VERSION(4, 12, 0)
                if (fw->grid_mode) {
                    gtk_grid_view_scroll_to(GTK_GRID_VIEW(fw->grid_view), i, GTK_LIST_SCROLL_SELECT, nullptr);
                } else {
                    gtk_list_view_scroll_to(GTK_LIST_VIEW(fw->list_view), i, GTK_LIST_SCROLL_SELECT, nullptr);
                }
#endif
                break;
            }
        }
        fw->pending_select.clear();
    }

    update_status_bar(fw);
}

void rebuild_home_view(FilesWin *fw) {
    if (!fw || !fw->home_box) return;
    clear_box_children(fw->home_box);

    std::string q = to_lower_copy(trim_copy(fw->search_entry ? gtk_editable_get_text(GTK_EDITABLE(fw->search_entry)) : ""));
    fw->home_volumes = list_disk_volumes();

    GtkWidget *head = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 10);
    GtkWidget *title_col = gtk_box_new(GTK_ORIENTATION_VERTICAL, 2);
    gtk_widget_set_hexpand(title_col, TRUE);
    GtkWidget *htitle = gtk_label_new("此电脑");
    gtk_widget_add_css_class(htitle, "sf-ql-title");
    gtk_widget_set_halign(htitle, GTK_ALIGN_START);
    GtkWidget *hsub = gtk_label_new("查看本机磁盘分区与外置挂载设备空间");
    gtk_widget_add_css_class(hsub, "sf-muted");
    gtk_widget_set_halign(hsub, GTK_ALIGN_START);
    gtk_box_append(GTK_BOX(title_col), htitle);
    gtk_box_append(GTK_BOX(title_col), hsub);

    GtkWidget *ref_btn = gtk_button_new_with_label("刷新空间");
    gtk_widget_add_css_class(ref_btn, "sf-tool-btn");
    g_signal_connect(ref_btn, "clicked", G_CALLBACK(+[](GtkButton *, gpointer d) {
        refresh_current_dir(static_cast<FilesWin *>(d));
    }), fw);
    gtk_box_append(GTK_BOX(head), title_col);
    gtk_box_append(GTK_BOX(head), ref_btn);
    gtk_box_append(GTK_BOX(fw->home_box), head);

    std::vector<DiskVolumeInfo> visible_vols;
    for (const auto &v : fw->home_volumes) {
        if (!q.empty()) {
            std::string hay = to_lower_copy(v.name + " " + v.mount_path.string() + " " + v.fs_type + " " + v.device);
            if (hay.find(q) == std::string::npos) continue;
        }
        visible_vols.push_back(v);
    }

    GtkWidget *sec2 = gtk_label_new(("设备和驱动器 (" + std::to_string(visible_vols.size()) + ")").c_str());
    gtk_widget_add_css_class(sec2, "sf-home-section");
    gtk_widget_set_halign(sec2, GTK_ALIGN_START);
    gtk_box_append(GTK_BOX(fw->home_box), sec2);

    if (visible_vols.empty()) {
        GtkWidget *empty = gtk_label_new("没有匹配的磁盘驱动器");
        gtk_widget_add_css_class(empty, "sf-muted");
        gtk_widget_set_halign(empty, GTK_ALIGN_START);
        gtk_box_append(GTK_BOX(fw->home_box), empty);
        return;
    }

    GtkWidget *dgrid = gtk_flow_box_new();
    gtk_flow_box_set_selection_mode(GTK_FLOW_BOX(dgrid), GTK_SELECTION_NONE);
    gtk_flow_box_set_homogeneous(GTK_FLOW_BOX(dgrid), TRUE);
    gtk_flow_box_set_min_children_per_line(GTK_FLOW_BOX(dgrid), 1);
    gtk_flow_box_set_max_children_per_line(GTK_FLOW_BOX(dgrid), 3);
    gtk_flow_box_set_column_spacing(GTK_FLOW_BOX(dgrid), 12);
    gtk_flow_box_set_row_spacing(GTK_FLOW_BOX(dgrid), 12);

    for (const auto &v : visible_vols) {
        GtkWidget *btn = gtk_button_new();
        gtk_widget_add_css_class(btn, "sf-home-card");
        gtk_widget_add_css_class(btn, "sf-drive-card");

        GtkWidget *card_box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 8);

        GtkWidget *top_row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 10);
        GtkWidget *ico = gtk_image_new_from_icon_name(
            v.removable ? "drive-removable-media-symbolic" : "drive-harddisk-symbolic");
        gtk_image_set_pixel_size(GTK_IMAGE(ico), 32);
        gtk_widget_add_css_class(ico, "sf-ico-dir");

        GtkWidget *name_col = gtk_box_new(GTK_ORIENTATION_VERTICAL, 2);
        gtk_widget_set_hexpand(name_col, TRUE);
        std::string display_title = v.mount_path == fs::path("/")
            ? (v.name + " (/)")
            : (v.name + " (" + v.mount_path.string() + ")");
        GtkWidget *title_lbl = gtk_label_new(display_title.c_str());
        gtk_widget_add_css_class(title_lbl, "sf-drive-title");
        gtk_widget_set_halign(title_lbl, GTK_ALIGN_START);
        gtk_label_set_ellipsize(GTK_LABEL(title_lbl), PANGO_ELLIPSIZE_MIDDLE);

        GtkWidget *dev_lbl = gtk_label_new(v.device.c_str());
        gtk_widget_add_css_class(dev_lbl, "sf-muted");
        gtk_widget_set_halign(dev_lbl, GTK_ALIGN_START);
        gtk_label_set_ellipsize(GTK_LABEL(dev_lbl), PANGO_ELLIPSIZE_MIDDLE);
        gtk_box_append(GTK_BOX(name_col), title_lbl);
        gtk_box_append(GTK_BOX(name_col), dev_lbl);

        GtkWidget *fs_lbl = gtk_label_new(v.fs_type.c_str());
        gtk_widget_add_css_class(fs_lbl, "sf-drive-fs");
        gtk_widget_set_valign(fs_lbl, GTK_ALIGN_START);

        gtk_box_append(GTK_BOX(top_row), ico);
        gtk_box_append(GTK_BOX(top_row), name_col);
        gtk_box_append(GTK_BOX(top_row), fs_lbl);

        double used_ratio = 0.0;
        std::uintmax_t used_bytes = 0;
        if (v.total_bytes > 0) {
            used_bytes = (v.total_bytes >= v.available_bytes) ? (v.total_bytes - v.available_bytes) : 0;
            used_ratio = std::clamp(static_cast<double>(used_bytes) / static_cast<double>(v.total_bytes), 0.0, 1.0);
        }
        GtkWidget *prog = gtk_progress_bar_new();
        gtk_progress_bar_set_fraction(GTK_PROGRESS_BAR(prog), used_ratio);
        gtk_widget_add_css_class(prog, "sf-drive-prog");
        if (used_ratio >= 0.92) gtk_widget_add_css_class(prog, "is-full");
        else if (used_ratio >= 0.80) gtk_widget_add_css_class(prog, "is-warn");

        GtkWidget *bot_row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
        std::string space_txt = v.total_bytes > 0
            ? ("可用 " + format_size(v.available_bytes) + "，共 " + format_size(v.total_bytes))
            : "容量未知";
        GtkWidget *sp_lbl = gtk_label_new(space_txt.c_str());
        gtk_widget_add_css_class(sp_lbl, "sf-muted");
        gtk_widget_set_hexpand(sp_lbl, TRUE);
        gtk_widget_set_halign(sp_lbl, GTK_ALIGN_START);

        int pct = static_cast<int>(used_ratio * 100.0 + 0.5);
        GtkWidget *pct_lbl = gtk_label_new(("已用 " + std::to_string(pct) + "%").c_str());
        gtk_widget_add_css_class(pct_lbl, "sf-muted");
        gtk_widget_set_halign(pct_lbl, GTK_ALIGN_END);

        gtk_box_append(GTK_BOX(bot_row), sp_lbl);
        gtk_box_append(GTK_BOX(bot_row), pct_lbl);

        gtk_box_append(GTK_BOX(card_box), top_row);
        gtk_box_append(GTK_BOX(card_box), prog);
        gtk_box_append(GTK_BOX(card_box), bot_row);
        gtk_button_set_child(GTK_BUTTON(btn), card_box);
        gtk_widget_set_tooltip_text(btn, (v.mount_path.string() + " (" + v.device + ")").c_str());

        auto *p = new fs::path(v.mount_path);
        g_object_set_data_full(G_OBJECT(btn), "sf-path", p, +[](gpointer x) { delete static_cast<fs::path *>(x); });
        g_signal_connect(btn, "clicked", G_CALLBACK(+[](GtkButton *b, gpointer d) {
            auto *target = static_cast<fs::path *>(g_object_get_data(G_OBJECT(b), "sf-path"));
            if (target) navigate_to(static_cast<FilesWin *>(d), *target, true);
        }), fw);
        gtk_flow_box_insert(GTK_FLOW_BOX(dgrid), btn, -1);
    }
    gtk_box_append(GTK_BOX(fw->home_box), dgrid);
}

void update_directory_location(FilesWin *fw) {
    bool in_home = is_computer_home(fw->current_dir);
    gtk_widget_set_sensitive(fw->btn_back, fw->hist_idx > 0);
    gtk_widget_set_sensitive(fw->btn_fwd, fw->hist_idx + 1 < static_cast<int>(fw->history.size()));
    gtk_widget_set_sensitive(fw->btn_up, !in_home && fw->current_dir.has_parent_path() && fw->current_dir.parent_path() != fw->current_dir);
    if (fw->btn_new_dir) gtk_widget_set_sensitive(fw->btn_new_dir, !in_home);
    if (fw->btn_hidden) gtk_widget_set_sensitive(fw->btn_hidden, !in_home);
    if (fw->btn_view_mode) gtk_widget_set_sensitive(fw->btn_view_mode, !in_home);

    std::string title = fw->current_dir.filename().string();
    if (is_in_trash_dir(fw->current_dir)) title = "回收站";
    else if (title.empty()) title = fw->current_dir.string();
    gtk_window_set_title(fw->win, ("Spinel Files · " + title).c_str());

    if (fw->btn_empty_trash) {
        bool in_trash = is_in_trash_dir(fw->current_dir);
        gtk_widget_set_visible(fw->btn_empty_trash, in_trash);
        gtk_widget_set_sensitive(fw->btn_empty_trash, in_trash && trash_has_items());
    }
    if (fw->btn_restore_trash) {
        bool in_trash = is_in_trash_dir(fw->current_dir);
        gtk_widget_set_visible(fw->btn_restore_trash, in_trash);
        gtk_widget_set_sensitive(fw->btn_restore_trash, in_trash && !fw->selected_paths.empty());
    }

    rebuild_sidebar(fw);
    rebuild_breadcrumbs(fw);
    if (!fw->tabs.empty() && fw->active_tab < fw->tabs.size()) {
        fw->tabs[fw->active_tab].dir = fw->current_dir;
        fw->tabs[fw->active_tab].history = fw->history;
        fw->tabs[fw->active_tab].hist_idx = fw->hist_idx;
        fw->tabs[fw->active_tab].grid_mode = fw->grid_mode;
        fw->tabs[fw->active_tab].column_mode = fw->column_mode;
        rebuild_tab_bar(fw);
    }
}

struct DirScanResult {
    std::vector<DirItem> items;
    std::string error;
};

template <typename Callback>
void start_dir_scan_task(GCancellable *&slot,
                         const fs::path &dir,
                         Callback on_done) {
    if (slot) {
        g_cancellable_cancel(slot);
        g_clear_object(&slot);
    }
    slot = g_cancellable_new();
    struct Request {
        fs::path dir;
        std::function<void(DirScanResult)> done;
    };
    auto *req = new Request{dir, std::move(on_done)};
    g_autoptr(GTask) task = g_task_new(nullptr, slot, +[](GObject *, GAsyncResult *res, gpointer) {
        auto *req = static_cast<Request *>(g_task_get_task_data(G_TASK(res)));
        g_autoptr(GError) err = nullptr;
        std::unique_ptr<DirScanResult> out(
            static_cast<DirScanResult *>(g_task_propagate_pointer(G_TASK(res), &err)));
        if (!out) return;
        req->done(std::move(*out));
    }, nullptr);
    g_task_set_task_data(task, req, +[](gpointer p) { delete static_cast<Request *>(p); });
    g_task_run_in_thread(task, +[](GTask *task, gpointer, gpointer data, GCancellable *cancel) {
        auto *req = static_cast<Request *>(data);
        auto *out = new DirScanResult();
        out->items = scan_dir_posix(req->dir, &out->error, [cancel] {
            return g_cancellable_is_cancelled(cancel) != FALSE;
        });
        if (g_cancellable_is_cancelled(cancel)) {
            delete out;
            g_task_return_new_error(task, G_IO_ERROR, G_IO_ERROR_CANCELLED, "Cancelled");
            return;
        }
        g_task_return_pointer(task, out, +[](gpointer p) { delete static_cast<DirScanResult *>(p); });
    });
}

void refresh_current_dir(FilesWin *fw) {
    update_directory_location(fw);
    bool in_home = is_computer_home(fw->current_dir);
    gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(fw->content_scroll),
                                   GTK_POLICY_AUTOMATIC, GTK_POLICY_AUTOMATIC);
    if (in_home) {
        if (fw->scan_cancel) {
            g_cancellable_cancel(fw->scan_cancel);
            g_clear_object(&fw->scan_cancel);
        }
        ++(*fw->scan_gen);
        trim_columns(fw, 0);
        gtk_window_set_title(fw->win, "Spinel Files · 此电脑");
        if (fw->btn_empty_trash) gtk_widget_set_visible(fw->btn_empty_trash, FALSE);
        if (fw->btn_restore_trash) gtk_widget_set_visible(fw->btn_restore_trash, FALSE);
        rebuild_sidebar(fw);
        rebuild_breadcrumbs(fw);
        fw->scanning = false;
        rebuild_home_view(fw);
        gtk_stack_set_visible_child_name(GTK_STACK(fw->view_stack), "home");
        update_status_bar(fw);
        return;
    }

    if (fw->column_mode) {
        if (fw->scan_cancel) {
            g_cancellable_cancel(fw->scan_cancel);
            g_clear_object(&fw->scan_cancel);
        }
        refresh_columns(fw);
        return;
    }

    fw->scanning = true;
    update_status_bar(fw);

    uint64_t gen = ++(*fw->scan_gen);
    fs::path dir = fw->current_dir;
    auto alive = fw->alive;
    auto gen_ptr = fw->scan_gen;

    start_dir_scan_task(fw->scan_cancel, dir, [fw, alive, gen_ptr, gen](DirScanResult res) {
        if (!alive->load() || gen_ptr->load() != gen) return;
        fw->scanning = false;
        fw->items = std::move(res.items);
        apply_visible_filter(fw);
    });
}

void navigate_to(FilesWin *fw, const fs::path &dir, bool record_history) {
    fs::path clean = dir;
    if (!is_computer_home(dir)) {
        std::error_code ec;
        clean = fs::weakly_canonical(dir, ec);
        if (ec || !fs::is_directory(clean, ec)) {
            clean = dir;
            if (!fs::is_directory(clean, ec)) {
                show_error_alert(fw, "无法打开目录", dir.string());
                return;
            }
        }
    }
    if (record_history) {
        if (fw->hist_idx >= 0 && fw->hist_idx < static_cast<int>(fw->history.size()) && fw->history[fw->hist_idx] == clean) {
            refresh_current_dir(fw);
            return;
        }
        if (fw->hist_idx + 1 < static_cast<int>(fw->history.size())) {
            fw->history.resize(static_cast<size_t>(fw->hist_idx + 1));
        }
        fw->history.push_back(clean);
        fw->hist_idx = static_cast<int>(fw->history.size()) - 1;
    }
    fw->current_dir = clean;
    if (fw->column_mode && !is_computer_home(clean)) navigate_columns(fw, clean);
    fw->selected_path.clear();
    refresh_current_dir(fw);
}

void set_path_edit_mode(FilesWin *fw, bool on) {
    fw->path_edit_mode = on;
    gtk_widget_set_visible(fw->crumb_scroll, !on);
    gtk_widget_set_visible(fw->path_entry, on);
    if (on) {
        gtk_editable_set_text(GTK_EDITABLE(fw->path_entry), fw->current_dir.string().c_str());
        gtk_widget_grab_focus(fw->path_entry);
    }
}

void clear_badge_classes(GtkWidget *ico) {
    for (const char *c : {"sf-ico-dir", "sf-ico-img", "sf-ico-vid", "sf-ico-aud",
                          "sf-ico-arc", "sf-ico-code", "sf-ico-exec", "sf-ico-file"}) {
        gtk_widget_remove_css_class(ico, c);
    }
}

void attach_item_drag_and_drop(GtkWidget *item_widget, FilesWin *fw) {
    GtkDragSource *drag = gtk_drag_source_new();
    gtk_drag_source_set_actions(drag, static_cast<GdkDragAction>(GDK_ACTION_MOVE | GDK_ACTION_COPY));
    g_signal_connect(drag, "prepare", G_CALLBACK(+[](GtkDragSource *src, double, double, gpointer d) -> GdkContentProvider * {
        auto *win = static_cast<FilesWin *>(d);
        if (!win || is_in_trash_dir(win->current_dir)) return nullptr;
        GtkWidget *w = gtk_event_controller_get_widget(GTK_EVENT_CONTROLLER(src));
        auto *li = static_cast<GtkListItem *>(g_object_get_data(G_OBJECT(w), "sf-li"));
        auto *fobj = li ? reinterpret_cast<_SpinelFileObj *>(gtk_list_item_get_item(li)) : nullptr;
        if (!fobj || !fobj->item) return nullptr;
        std::vector<fs::path> drag_paths = get_selected_paths(win);
        if (std::find(drag_paths.begin(), drag_paths.end(), fobj->item->path) == drag_paths.end()) {
            drag_paths = {fobj->item->path};
        }
        std::string payload = encode_drag_paths(drag_paths);
        if (payload.empty()) return nullptr;
        return gdk_content_provider_new_typed(G_TYPE_STRING, payload.c_str());
    }), fw);
    gtk_widget_add_controller(item_widget, GTK_EVENT_CONTROLLER(drag));

    attach_dir_drop_target(item_widget, fw, [item_widget]() {
        auto *li = static_cast<GtkListItem *>(g_object_get_data(G_OBJECT(item_widget), "sf-li"));
        auto *fobj = li ? reinterpret_cast<_SpinelFileObj *>(gtk_list_item_get_item(li)) : nullptr;
        if (fobj && fobj->item && fobj->item->is_dir) {
            return fobj->item->path;
        }
        return fs::path{};
    });
}

void bind_grid_thumbnail(FilesWin *fw, GtkWidget *ico, const DirItem &it, const FileBadge &badge) {
    std::string key = it.path.string();
    auto *bound_copy = new std::string(key);
    g_object_set_data_full(G_OBJECT(ico), "sf-bound-path", bound_copy, +[](gpointer p) {
        delete static_cast<std::string *>(p);
    });

    if (it.is_dir || !is_image_file(it.path) || it.size == 0 || it.size > 25ULL * 1024ULL * 1024ULL) {
        gtk_image_set_from_icon_name(GTK_IMAGE(ico), badge.icon_name);
        gtk_widget_add_css_class(ico, badge.css_class);
        return;
    }

    auto cached = fw->thumb_cache.find(key);
    if (cached != fw->thumb_cache.end() && cached->second) {
        gtk_image_set_from_paintable(GTK_IMAGE(ico), GDK_PAINTABLE(cached->second));
        return;
    }

    gtk_image_set_from_icon_name(GTK_IMAGE(ico), badge.icon_name);
    gtk_widget_add_css_class(ico, badge.css_class);

    if (fw->thumb_inflight.count(key)) return;
    fw->thumb_inflight.insert(key);

    g_object_ref(ico);
    auto alive = fw->alive;
    launch_async_task("files:thumb:" + std::to_string(std::hash<std::string>{}(key)), [fw, alive, ico, key]() {
        GError *err = nullptr;
        GdkPixbuf *pb = gdk_pixbuf_new_from_file_at_scale(key.c_str(), 112, 112, TRUE, &err);
        if (err) g_error_free(err);

        struct ThumbMsg {
            FilesWin *fw;
            std::shared_ptr<std::atomic<bool>> alive;
            GtkWidget *ico;
            std::string key;
            GdkPixbuf *pb;
        };
        auto *msg = new ThumbMsg{fw, alive, ico, key, pb};
        g_idle_add(+[](gpointer d) -> gboolean {
            std::unique_ptr<ThumbMsg> m(static_cast<ThumbMsg *>(d));
            if (m->alive->load()) {
                m->fw->thumb_inflight.erase(m->key);
                if (m->pb) {
                    GdkTexture *tex = nullptr;
                    int w = gdk_pixbuf_get_width(m->pb);
                    int h = gdk_pixbuf_get_height(m->pb);
                    int ch = gdk_pixbuf_get_n_channels(m->pb);
                    if (w > 0 && h > 0 && gdk_pixbuf_get_bits_per_sample(m->pb) == 8 && (ch == 3 || ch == 4)) {
                        if (GBytes *bytes = gdk_pixbuf_read_pixel_bytes(m->pb)) {
                            tex = gdk_memory_texture_new(
                                w, h,
                                ch == 4 ? GDK_MEMORY_R8G8B8A8 : GDK_MEMORY_R8G8B8,
                                bytes,
                                static_cast<gsize>(gdk_pixbuf_get_rowstride(m->pb))
                            );
                            g_bytes_unref(bytes);
                        }
                    }
                    if (tex) {
                        while (m->fw->thumb_lru.size() >= 240) {
                            std::string evict = std::move(m->fw->thumb_lru.front());
                            m->fw->thumb_lru.erase(m->fw->thumb_lru.begin());
                            auto it_ev = m->fw->thumb_cache.find(evict);
                            if (it_ev != m->fw->thumb_cache.end()) {
                                if (it_ev->second) g_object_unref(it_ev->second);
                                m->fw->thumb_cache.erase(it_ev);
                            }
                        }
                        auto prev = m->fw->thumb_cache.find(m->key);
                        if (prev != m->fw->thumb_cache.end()) {
                            if (prev->second) g_object_unref(prev->second);
                            prev->second = tex;
                        } else {
                            m->fw->thumb_cache.emplace(m->key, tex);
                            m->fw->thumb_lru.push_back(m->key);
                        }
                        auto *cur = static_cast<std::string *>(g_object_get_data(G_OBJECT(m->ico), "sf-bound-path"));
                        if (cur && *cur == m->key) {
                            clear_badge_classes(m->ico);
                            gtk_image_set_from_paintable(GTK_IMAGE(m->ico), GDK_PAINTABLE(tex));
                        }
                    }
                }
            }
            if (m->pb) g_object_unref(m->pb);
            g_object_unref(m->ico);
            return G_SOURCE_REMOVE;
        }, msg);
    });
}

GtkListItemFactory *create_item_factory(FilesWin *fw, bool is_grid) {
    GtkListItemFactory *fac = gtk_signal_list_item_factory_new();

    if (!is_grid) {
        g_signal_connect(fac, "setup", G_CALLBACK(+[](GtkListItemFactory *, GtkListItem *li, gpointer d) {
            auto *win = static_cast<FilesWin *>(d);
            GtkWidget *row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 10);
            gtk_widget_add_css_class(row, "sf-row");
            GtkWidget *ico = gtk_image_new();
            GtkWidget *name = gtk_label_new("");
            gtk_widget_set_hexpand(name, TRUE);
            gtk_widget_set_halign(name, GTK_ALIGN_START);
            gtk_label_set_ellipsize(GTK_LABEL(name), PANGO_ELLIPSIZE_END);

            GtkWidget *sz = gtk_label_new("");
            gtk_widget_add_css_class(sz, "sf-muted");
            gtk_widget_set_size_request(sz, 86, -1);
            gtk_label_set_xalign(GTK_LABEL(sz), 1.0f);

            GtkWidget *mt = gtk_label_new("");
            gtk_widget_add_css_class(mt, "sf-muted");
            gtk_widget_set_size_request(mt, 130, -1);
            gtk_label_set_xalign(GTK_LABEL(mt), 1.0f);

            gtk_box_append(GTK_BOX(row), ico);
            gtk_box_append(GTK_BOX(row), name);
            gtk_box_append(GTK_BOX(row), sz);
            gtk_box_append(GTK_BOX(row), mt);

            g_object_set_data(G_OBJECT(row), "sf-ico", ico);
            g_object_set_data(G_OBJECT(row), "sf-name", name);
            g_object_set_data(G_OBJECT(row), "sf-sz", sz);
            g_object_set_data(G_OBJECT(row), "sf-mt", mt);
            g_object_set_data(G_OBJECT(row), "sf-li", li);

            GtkGesture *click3 = gtk_gesture_click_new();
            gtk_gesture_single_set_button(GTK_GESTURE_SINGLE(click3), 3);
            g_signal_connect(click3, "pressed", G_CALLBACK(+[](GtkGestureClick *g, gint, gdouble x, gdouble y, gpointer wd) {
                auto *fwin = static_cast<FilesWin *>(wd);
                GtkWidget *w = gtk_event_controller_get_widget(GTK_EVENT_CONTROLLER(g));
                auto *item = static_cast<GtkListItem *>(g_object_get_data(G_OBJECT(w), "sf-li"));
                auto *fobj = item ? reinterpret_cast<_SpinelFileObj *>(gtk_list_item_get_item(item)) : nullptr;
                if (fobj && fobj->item) {
                    guint pos = gtk_list_item_get_position(item);
                    if (!gtk_selection_model_is_selected(GTK_SELECTION_MODEL(fwin->selection), pos)) {
                        gtk_selection_model_select_item(GTK_SELECTION_MODEL(fwin->selection), pos, TRUE);
                        sync_selection_cache(fwin);
                    }
                    show_context_menu(fwin, w, x, y, fobj->item->path);
                }
            }), win);
            gtk_widget_add_controller(row, GTK_EVENT_CONTROLLER(click3));
            GtkGesture *click2 = gtk_gesture_click_new();
            gtk_gesture_single_set_button(GTK_GESTURE_SINGLE(click2), 2);
            g_signal_connect(click2, "pressed", G_CALLBACK(+[](GtkGestureClick *g, gint, gdouble, gdouble, gpointer wd) {
                auto *fwin = static_cast<FilesWin *>(wd);
                GtkWidget *w = gtk_event_controller_get_widget(GTK_EVENT_CONTROLLER(g));
                auto *item = static_cast<GtkListItem *>(g_object_get_data(G_OBJECT(w), "sf-li"));
                auto *fobj = item ? reinterpret_cast<_SpinelFileObj *>(gtk_list_item_get_item(item)) : nullptr;
                if (fobj && fobj->item && fobj->item->is_dir) {
                    gtk_gesture_set_state(GTK_GESTURE(g), GTK_EVENT_SEQUENCE_CLAIMED);
                    open_new_tab(fwin, fobj->item->path);
                }
            }), win);
            gtk_widget_add_controller(row, GTK_EVENT_CONTROLLER(click2));
            attach_item_drag_and_drop(row, win);
            gtk_list_item_set_child(li, row);
        }), fw);

        g_signal_connect(fac, "bind", G_CALLBACK(+[](GtkListItemFactory *, GtkListItem *li, gpointer) {
            GtkWidget *row = gtk_list_item_get_child(li);
            auto *fobj = reinterpret_cast<_SpinelFileObj *>(gtk_list_item_get_item(li));
            if (!row || !fobj || !fobj->item) return;
            const DirItem &it = *fobj->item;
            FileBadge badge = classify_item(it);

            GtkWidget *ico = static_cast<GtkWidget *>(g_object_get_data(G_OBJECT(row), "sf-ico"));
            GtkWidget *name = static_cast<GtkWidget *>(g_object_get_data(G_OBJECT(row), "sf-name"));
            GtkWidget *sz = static_cast<GtkWidget *>(g_object_get_data(G_OBJECT(row), "sf-sz"));
            GtkWidget *mt = static_cast<GtkWidget *>(g_object_get_data(G_OBJECT(row), "sf-mt"));

            clear_badge_classes(ico);
            gtk_image_set_from_icon_name(GTK_IMAGE(ico), badge.icon_name);
            gtk_widget_add_css_class(ico, badge.css_class);
            gtk_label_set_text(GTK_LABEL(name), it.name.c_str());
            gtk_label_set_text(GTK_LABEL(sz), it.is_dir ? "文件夹" : format_size(it.size).c_str());
            gtk_label_set_text(GTK_LABEL(mt), format_time(it.mtime).c_str());
        }), fw);
    } else {
        g_signal_connect(fac, "setup", G_CALLBACK(+[](GtkListItemFactory *, GtkListItem *li, gpointer d) {
            auto *win = static_cast<FilesWin *>(d);
            GtkWidget *card = gtk_box_new(GTK_ORIENTATION_VERTICAL, 6);
            gtk_widget_add_css_class(card, "sf-grid-card");
            GtkWidget *ico = gtk_image_new();
            gtk_image_set_pixel_size(GTK_IMAGE(ico), 56);
            GtkWidget *name = gtk_label_new("");
            gtk_label_set_max_width_chars(GTK_LABEL(name), 14);
            gtk_label_set_ellipsize(GTK_LABEL(name), PANGO_ELLIPSIZE_END);
            GtkWidget *sub = gtk_label_new("");
            gtk_widget_add_css_class(sub, "sf-muted");

            gtk_box_append(GTK_BOX(card), ico);
            gtk_box_append(GTK_BOX(card), name);
            gtk_box_append(GTK_BOX(card), sub);

            g_object_set_data(G_OBJECT(card), "sf-ico", ico);
            g_object_set_data(G_OBJECT(card), "sf-name", name);
            g_object_set_data(G_OBJECT(card), "sf-sub", sub);
            g_object_set_data(G_OBJECT(card), "sf-li", li);

            GtkGesture *click3 = gtk_gesture_click_new();
            gtk_gesture_single_set_button(GTK_GESTURE_SINGLE(click3), 3);
            g_signal_connect(click3, "pressed", G_CALLBACK(+[](GtkGestureClick *g, gint, gdouble x, gdouble y, gpointer wd) {
                auto *fwin = static_cast<FilesWin *>(wd);
                GtkWidget *w = gtk_event_controller_get_widget(GTK_EVENT_CONTROLLER(g));
                auto *item = static_cast<GtkListItem *>(g_object_get_data(G_OBJECT(w), "sf-li"));
                auto *fobj = item ? reinterpret_cast<_SpinelFileObj *>(gtk_list_item_get_item(item)) : nullptr;
                if (fobj && fobj->item) {
                    guint pos = gtk_list_item_get_position(item);
                    if (!gtk_selection_model_is_selected(GTK_SELECTION_MODEL(fwin->selection), pos)) {
                        gtk_selection_model_select_item(GTK_SELECTION_MODEL(fwin->selection), pos, TRUE);
                        sync_selection_cache(fwin);
                    }
                    show_context_menu(fwin, w, x, y, fobj->item->path);
                }
            }), win);
            gtk_widget_add_controller(card, GTK_EVENT_CONTROLLER(click3));
            GtkGesture *click2 = gtk_gesture_click_new();
            gtk_gesture_single_set_button(GTK_GESTURE_SINGLE(click2), 2);
            g_signal_connect(click2, "pressed", G_CALLBACK(+[](GtkGestureClick *g, gint, gdouble, gdouble, gpointer wd) {
                auto *fwin = static_cast<FilesWin *>(wd);
                GtkWidget *w = gtk_event_controller_get_widget(GTK_EVENT_CONTROLLER(g));
                auto *item = static_cast<GtkListItem *>(g_object_get_data(G_OBJECT(w), "sf-li"));
                auto *fobj = item ? reinterpret_cast<_SpinelFileObj *>(gtk_list_item_get_item(item)) : nullptr;
                if (fobj && fobj->item && fobj->item->is_dir) {
                    gtk_gesture_set_state(GTK_GESTURE(g), GTK_EVENT_SEQUENCE_CLAIMED);
                    open_new_tab(fwin, fobj->item->path);
                }
            }), win);
            gtk_widget_add_controller(card, GTK_EVENT_CONTROLLER(click2));
            attach_item_drag_and_drop(card, win);
            gtk_list_item_set_child(li, card);
        }), fw);

        g_signal_connect(fac, "bind", G_CALLBACK(+[](GtkListItemFactory *, GtkListItem *li, gpointer d) {
            auto *win = static_cast<FilesWin *>(d);
            GtkWidget *card = gtk_list_item_get_child(li);
            auto *fobj = reinterpret_cast<_SpinelFileObj *>(gtk_list_item_get_item(li));
            if (!card || !fobj || !fobj->item) return;
            const DirItem &it = *fobj->item;
            FileBadge badge = classify_item(it);

            GtkWidget *ico = static_cast<GtkWidget *>(g_object_get_data(G_OBJECT(card), "sf-ico"));
            GtkWidget *name = static_cast<GtkWidget *>(g_object_get_data(G_OBJECT(card), "sf-name"));
            GtkWidget *sub = static_cast<GtkWidget *>(g_object_get_data(G_OBJECT(card), "sf-sub"));

            clear_badge_classes(ico);
            bind_grid_thumbnail(win, ico, it, badge);
            gtk_label_set_text(GTK_LABEL(name), it.name.c_str());
            gtk_label_set_text(GTK_LABEL(sub), it.is_dir ? "文件夹" : format_size(it.size).c_str());
        }), fw);
    }
    return fac;
}

void activate_column(DirectoryColumn *column) {
    if (column->updating || !column->alive->load() || !column->window->column_mode) return;
    auto *fw = column->window;
    fw->active_column = column;
    fw->current_dir = column->path;
    if (fw->hist_idx < 0 || fw->history[fw->hist_idx] != column->path) {
        fw->history.resize(static_cast<size_t>(fw->hist_idx + 1));
        fw->history.push_back(column->path);
        fw->hist_idx = static_cast<int>(fw->history.size()) - 1;
    }
    fw->visible_count = g_list_model_get_n_items(G_LIST_MODEL(column->store));
    fw->scanning = column->loading;
    sync_selection_cache(fw);
    update_directory_location(fw);
    update_status_bar(fw);
}

// Focus and selection travel together, including columns that finish loading later.
void focus_directory_column(DirectoryColumn *column) {
    auto *fw = column->window;
    activate_column(column);
    gtk_widget_grab_focus(column->view);
    column->keyboard_focus_pending = column->loading;
    if (!column->loading && g_list_model_get_n_items(G_LIST_MODEL(column->store)) > 0) {
        GtkBitset *selected = gtk_selection_model_get_selection(GTK_SELECTION_MODEL(column->selection));
        guint position = gtk_bitset_is_empty(selected) ? 0 : gtk_bitset_get_minimum(selected);
        gtk_bitset_unref(selected);
#if GTK_CHECK_VERSION(4, 12, 0)
        gtk_list_view_scroll_to(GTK_LIST_VIEW(column->view), position,
            static_cast<GtkListScrollFlags>(GTK_LIST_SCROLL_FOCUS | GTK_LIST_SCROLL_SELECT), nullptr);
#else
        gtk_selection_model_select_item(GTK_SELECTION_MODEL(column->selection), position, TRUE);
#endif
    }
    graphene_rect_t bounds;
    if (gtk_widget_compute_bounds(column->box, fw->columns_box, &bounds)) {
        GtkAdjustment *adjustment = gtk_scrolled_window_get_hadjustment(GTK_SCROLLED_WINDOW(fw->columns_scroll));
        gtk_adjustment_clamp_page(adjustment, bounds.origin.x, bounds.origin.x + bounds.size.width);
    }
}

void trim_columns(FilesWin *fw, size_t keep) {
    while (fw->columns.size() > keep) {
        auto column = fw->columns.back();
        ++column->generation;
        column->updating = true;
        if (fw->active_column == column.get()) fw->active_column = nullptr;
        gtk_box_remove(GTK_BOX(fw->columns_box), column->box);
        fw->columns.pop_back();
    }
}

void filter_column(DirectoryColumn *column) {
    auto *fw = column->window;
    std::unordered_set<fs::path> selected;
    GtkBitset *bits = gtk_selection_model_get_selection(GTK_SELECTION_MODEL(column->selection));
    GtkBitsetIter iter{};
    guint position = 0;
    if (gtk_bitset_iter_init_first(&iter, bits, &position)) {
        do {
            auto *obj = reinterpret_cast<_SpinelFileObj *>(g_list_model_get_item(G_LIST_MODEL(column->store), position));
            if (obj && obj->item) selected.insert(obj->item->path);
            g_clear_object(&obj);
        } while (gtk_bitset_iter_next(&iter, &position));
    }
    gtk_bitset_unref(bits);
    std::string query = to_lower_copy(trim_copy(gtk_editable_get_text(GTK_EDITABLE(fw->search_entry))));
    std::vector<gpointer> objects;
    for (const auto &item : column->items) {
        if (!fw->show_hidden && !item.name.empty() && item.name.front() == '.') continue;
        if (!query.empty() && to_lower_copy(item.name).find(query) == std::string::npos) continue;
        objects.push_back(spinel_file_obj_new(item));
    }
    column->updating = true;
    g_list_store_splice(column->store, 0, g_list_model_get_n_items(G_LIST_MODEL(column->store)),
                        objects.data(), static_cast<guint>(objects.size()));
    GtkBitset *restored = gtk_bitset_new_empty();
    for (guint i = 0; i < objects.size(); ++i) {
        auto *obj = static_cast<_SpinelFileObj *>(objects[i]);
        if (selected.contains(obj->item->path)) gtk_bitset_add(restored, i);
        g_object_unref(obj);
    }
    GtkBitset *mask = gtk_bitset_new_range(0, static_cast<guint>(objects.size()));
    gtk_selection_model_set_selection(GTK_SELECTION_MODEL(column->selection), restored, mask);
    gtk_bitset_unref(restored);
    gtk_bitset_unref(mask);
    column->updating = false;
    if (!column->loading) {
        std::string message = column->error.empty() ? "此文件夹为空或没有匹配项" : "无法读取文件夹 · " + column->error;
        gtk_label_set_text(GTK_LABEL(column->message), message.c_str());
        gtk_widget_set_visible(column->message, objects.empty() || !column->error.empty());
    }
}

void filter_columns(FilesWin *fw) {
    for (const auto &column : fw->columns) filter_column(column.get());
    if (fw->active_column) activate_column(fw->active_column);
}

void load_column(const std::shared_ptr<DirectoryColumn> &column) {
    column->loading = true;
    gtk_label_set_text(GTK_LABEL(column->message), "正在读取目录…");
    gtk_widget_set_visible(column->message, TRUE);
    uint64_t generation = ++column->generation;
    auto alive = column->window->alive;
    fs::path path = column->path;
    start_dir_scan_task(column->scan_cancel, path, [column, alive, generation](DirScanResult res) {
        auto *col = column.get();
        if (!alive->load() || col->generation != generation) return;
        col->items = std::move(res.items);
        col->error = std::move(res.error);
        col->loading = false;
        filter_column(col);
        auto *fw = col->window;
        if (fw->active_column == col) {
            activate_column(col);
            if (!fw->pending_select.empty()) {
                fs::path target = std::exchange(fw->pending_select, {});
                for (guint i = 0; i < g_list_model_get_n_items(G_LIST_MODEL(col->store)); ++i) {
                    auto *obj = reinterpret_cast<_SpinelFileObj *>(g_list_model_get_item(G_LIST_MODEL(col->store), i));
                    bool match = obj->item->path == target;
                    g_object_unref(obj);
                    if (match) {
                        gtk_selection_model_select_item(GTK_SELECTION_MODEL(col->selection), i, TRUE);
#if GTK_CHECK_VERSION(4, 12, 0)
                        gtk_list_view_scroll_to(GTK_LIST_VIEW(col->view), i, GTK_LIST_SCROLL_SELECT, nullptr);
#endif
                        break;
                    }
                }
            }
        }
        if (col->keyboard_focus_pending && fw->active_column == col) {
            col->keyboard_focus_pending = false;
            focus_directory_column(col);
        }
    });
}

std::shared_ptr<DirectoryColumn> append_column(FilesWin *fw, const fs::path &path);

void column_selection_changed(DirectoryColumn *column) {
    if (column->updating || !column->alive->load() || !column->window->column_mode) return;
    auto *fw = column->window;
    activate_column(column);
    auto it = std::find_if(fw->columns.begin(), fw->columns.end(), [column](const auto &entry) {
        return entry.get() == column;
    });
    if (it == fw->columns.end()) return;
    size_t next = static_cast<size_t>(it - fw->columns.begin()) + 1;
    fs::path child;
    std::error_code error;
    if (fw->selected_paths.size() == 1 && fs::is_directory(fw->selected_path, error)) child = fw->selected_path;
    if (next < fw->columns.size() && fw->columns[next]->path == child) return;
    trim_columns(fw, next);
    if (!child.empty()) load_column(append_column(fw, child));
}

std::shared_ptr<DirectoryColumn> append_column(FilesWin *fw, const fs::path &path) {
    auto column = std::make_shared<DirectoryColumn>();
    column->window = fw;
    column->alive = fw->alive;
    column->path = path;
    column->store = g_list_store_new(spinel_file_obj_get_type());
    column->selection = gtk_multi_selection_new(G_LIST_MODEL(column->store));
    column->box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
    g_object_set_data_full(G_OBJECT(column->box), "sf-column-state",
                          new std::shared_ptr<DirectoryColumn>(column), +[](gpointer data) {
        delete static_cast<std::shared_ptr<DirectoryColumn> *>(data);
    });
    gtk_widget_add_css_class(column->box, "sf-column");
    gtk_widget_set_size_request(column->box, 260, -1);
    gtk_widget_set_vexpand(column->box, TRUE);
    std::string title = path.filename().empty() ? path.string() : path.filename().string();
    GtkWidget *heading = gtk_label_new(title.c_str());
    gtk_widget_add_css_class(heading, "sf-column-heading");
    gtk_label_set_xalign(GTK_LABEL(heading), 0.0f);
    gtk_label_set_ellipsize(GTK_LABEL(heading), PANGO_ELLIPSIZE_MIDDLE);
    gtk_widget_set_tooltip_text(heading, path.c_str());
    gtk_box_append(GTK_BOX(column->box), heading);

    auto *factory = gtk_signal_list_item_factory_new();
    g_signal_connect(factory, "setup", G_CALLBACK(+[](GtkListItemFactory *, GtkListItem *li, gpointer data) {
        auto *column = static_cast<DirectoryColumn *>(data);
        GtkWidget *row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
        gtk_widget_add_css_class(row, "sf-row");
        GtkWidget *icon = gtk_image_new();
        GtkWidget *label = gtk_label_new("");
        gtk_widget_set_hexpand(label, TRUE);
        gtk_label_set_xalign(GTK_LABEL(label), 0.0f);
        gtk_label_set_ellipsize(GTK_LABEL(label), PANGO_ELLIPSIZE_MIDDLE);
        GtkWidget *arrow = gtk_image_new_from_icon_name("go-next-symbolic");
        gtk_widget_add_css_class(arrow, "sf-muted");
        gtk_box_append(GTK_BOX(row), icon);
        gtk_box_append(GTK_BOX(row), label);
        gtk_box_append(GTK_BOX(row), arrow);
        g_object_set_data(G_OBJECT(row), "sf-li", li);
        auto *menu = gtk_gesture_click_new();
        gtk_gesture_single_set_button(GTK_GESTURE_SINGLE(menu), 3);
        g_signal_connect(menu, "pressed", G_CALLBACK(+[](GtkGestureClick *gesture, gint, double x, double y, gpointer data) {
            auto *column = static_cast<DirectoryColumn *>(data);
            if (!column->alive->load()) return;
            auto *fw = column->window;
            GtkWidget *row = gtk_event_controller_get_widget(GTK_EVENT_CONTROLLER(gesture));
            auto *li = static_cast<GtkListItem *>(g_object_get_data(G_OBJECT(row), "sf-li"));
            auto *obj = reinterpret_cast<_SpinelFileObj *>(gtk_list_item_get_item(li));
            if (!obj || !obj->item) return;
            activate_column(column);
            guint position = gtk_list_item_get_position(li);
            column->updating = true;
            if (!gtk_selection_model_is_selected(GTK_SELECTION_MODEL(column->selection), position)) {
                gtk_selection_model_select_item(GTK_SELECTION_MODEL(column->selection), position, TRUE);
            }
            column->updating = false;
            sync_selection_cache(fw);
            gtk_gesture_set_state(GTK_GESTURE(gesture), GTK_EVENT_SEQUENCE_CLAIMED);
            show_context_menu(fw, row, x, y, obj->item->path);
        }), column);
        gtk_widget_add_controller(row, GTK_EVENT_CONTROLLER(menu));
        auto *mid_col = gtk_gesture_click_new();
        gtk_gesture_single_set_button(GTK_GESTURE_SINGLE(mid_col), 2);
        g_signal_connect(mid_col, "pressed", G_CALLBACK(+[](GtkGestureClick *gesture, gint, double, double, gpointer data) {
            auto *column = static_cast<DirectoryColumn *>(data);
            if (!column->alive->load()) return;
            GtkWidget *row = gtk_event_controller_get_widget(GTK_EVENT_CONTROLLER(gesture));
            auto *li = static_cast<GtkListItem *>(g_object_get_data(G_OBJECT(row), "sf-li"));
            auto *obj = reinterpret_cast<_SpinelFileObj *>(gtk_list_item_get_item(li));
            if (obj && obj->item && obj->item->is_dir) {
                gtk_gesture_set_state(GTK_GESTURE(gesture), GTK_EVENT_SEQUENCE_CLAIMED);
                open_new_tab(column->window, obj->item->path);
            }
        }), column);
        gtk_widget_add_controller(row, GTK_EVENT_CONTROLLER(mid_col));
        attach_item_drag_and_drop(row, column->window);
        gtk_list_item_set_child(li, row);
    }), column.get());
    g_signal_connect(factory, "bind", G_CALLBACK(+[](GtkListItemFactory *, GtkListItem *li, gpointer) {
        auto *obj = reinterpret_cast<_SpinelFileObj *>(gtk_list_item_get_item(li));
        GtkWidget *row = gtk_list_item_get_child(li);
        GtkWidget *icon = gtk_widget_get_first_child(row);
        GtkWidget *label = gtk_widget_get_next_sibling(icon);
        GtkWidget *arrow = gtk_widget_get_next_sibling(label);
        FileBadge badge = classify_item(*obj->item);
        clear_badge_classes(icon);
        gtk_image_set_from_icon_name(GTK_IMAGE(icon), badge.icon_name);
        gtk_widget_add_css_class(icon, badge.css_class);
        gtk_label_set_text(GTK_LABEL(label), obj->item->name.c_str());
        gtk_widget_set_visible(arrow, obj->item->is_dir);
        gtk_widget_set_tooltip_text(row, obj->item->name.c_str());
    }), nullptr);
    column->view = gtk_list_view_new(GTK_SELECTION_MODEL(g_object_ref(column->selection)), GTK_LIST_ITEM_FACTORY(factory));
    gtk_widget_add_css_class(column->view, "sf-listview");
    gtk_list_view_set_enable_rubberband(GTK_LIST_VIEW(column->view), TRUE);
    g_signal_connect(column->selection, "selection-changed", G_CALLBACK(+[](GtkSelectionModel *, guint, guint, gpointer data) {
        column_selection_changed(static_cast<DirectoryColumn *>(data));
    }), column.get());
    g_signal_connect(column->view, "activate", G_CALLBACK(+[](GtkListView *, guint position, gpointer data) {
        auto *column = static_cast<DirectoryColumn *>(data);
        if (!column->alive->load()) return;
        activate_column(column);
        auto *obj = reinterpret_cast<_SpinelFileObj *>(g_list_model_get_item(G_LIST_MODEL(column->store), position));
        if (!obj) return;
        fs::path path = obj->item->path;
        g_object_unref(obj);
        open_item_action(column->window, path);
    }), column.get());
    auto *focus = gtk_event_controller_focus_new();
    g_signal_connect(focus, "enter", G_CALLBACK(+[](GtkEventControllerFocus *, gpointer data) {
        activate_column(static_cast<DirectoryColumn *>(data));
    }), column.get());
    gtk_widget_add_controller(column->view, focus);
    GtkWidget *scroll = gtk_scrolled_window_new();
    gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(scroll), GTK_POLICY_NEVER, GTK_POLICY_AUTOMATIC);
    gtk_widget_set_vexpand(scroll, TRUE);
    gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(scroll), column->view);
    gtk_box_append(GTK_BOX(column->box), scroll);
    attach_dir_drop_target(scroll, fw, [path]() { return path; });
    column->message = gtk_label_new("正在读取目录…");
    gtk_widget_add_css_class(column->message, "sf-muted");
    gtk_widget_add_css_class(column->message, "sf-column-message");
    gtk_label_set_wrap(GTK_LABEL(column->message), TRUE);
    gtk_box_append(GTK_BOX(column->box), column->message);
    gtk_box_append(GTK_BOX(fw->columns_box), column->box);
    fw->columns.push_back(column);
    return column;
}

void navigate_columns(FilesWin *fw, const fs::path &path) {
    size_t keep = 0;
    for (size_t i = 0; i < fw->columns.size(); ++i) {
        if (fw->columns[i]->path == path) {
            trim_columns(fw, i + 1);
            fw->active_column = fw->columns[i].get();
            return;
        }
        if (fw->columns[i]->path == path.parent_path()) keep = i + 1;
    }
    trim_columns(fw, keep);
    fw->active_column = append_column(fw, path).get();
}

void refresh_columns(FilesWin *fw) {
    ++(*fw->scan_gen);
    if (!fw->active_column) navigate_columns(fw, fw->current_dir);
    for (const auto &column : fw->columns) load_column(column);
    fw->scanning = true;
    gtk_stack_set_visible_child_name(GTK_STACK(fw->view_stack), "columns");
    gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(fw->content_scroll), GTK_POLICY_NEVER, GTK_POLICY_NEVER);
    update_status_bar(fw);
}

GtkWidget *file_tool_button(const char *icon, const char *label) {
    GtkWidget *button = gtk_button_new_from_icon_name(icon);
    gtk_widget_add_css_class(button, "sf-tool-btn");
    gtk_widget_set_tooltip_text(button, label);
    gtk_accessible_update_property(GTK_ACCESSIBLE(button), GTK_ACCESSIBLE_PROPERTY_LABEL, label, -1);
    return button;
}

std::string tab_title_for_dir(const fs::path &dir) {
    if (is_computer_home(dir)) return "此电脑";
    if (is_in_trash_dir(dir)) return "回收站";
    std::string home = home_dir();
    if (!home.empty() && dir == fs::path(home)) return "主目录";
    std::string name = dir.filename().string();
    return name.empty() ? dir.string() : name;
}

void sync_active_tab_from_window(FilesWin *fw) {
    if (!fw || fw->tabs.empty() || fw->active_tab >= fw->tabs.size()) return;
    TabState &t = fw->tabs[fw->active_tab];
    t.dir = fw->current_dir;
    t.history = fw->history;
    t.hist_idx = fw->hist_idx;
    t.grid_mode = fw->grid_mode;
    t.column_mode = fw->column_mode;
    if (fw->search_entry) {
        t.filter = gtk_editable_get_text(GTK_EDITABLE(fw->search_entry));
    }
}

void rebuild_tab_bar(FilesWin *fw) {
    if (!fw || !fw->tab_bar || !fw->tab_items_box) return;
    clear_box_children(fw->tab_items_box);
    bool show = fw->tabs.size() > 1;
    gtk_widget_set_visible(fw->tab_bar, show);
    if (!show) return;

    for (size_t i = 0; i < fw->tabs.size(); ++i) {
        GtkWidget *pill = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 4);
        gtk_widget_add_css_class(pill, "sf-tab");
        if (i == fw->active_tab) gtk_widget_add_css_class(pill, "is-active");

        std::string title = tab_title_for_dir(fw->tabs[i].dir);
        GtkWidget *btn = gtk_button_new_with_label(title.c_str());
        gtk_button_set_has_frame(GTK_BUTTON(btn), FALSE);
        gtk_widget_add_css_class(btn, "sf-tab-btn");
        gtk_widget_set_tooltip_text(btn, fw->tabs[i].dir.c_str());
        if (GtkWidget *lbl = gtk_button_get_child(GTK_BUTTON(btn)); lbl && GTK_IS_LABEL(lbl)) {
            gtk_label_set_ellipsize(GTK_LABEL(lbl), PANGO_ELLIPSIZE_MIDDLE);
            gtk_label_set_max_width_chars(GTK_LABEL(lbl), 18);
        }
        g_object_set_data(G_OBJECT(btn), "sf-tab-idx", GSIZE_TO_POINTER(i));
        g_signal_connect(btn, "clicked", G_CALLBACK(+[](GtkButton *b, gpointer d) {
            size_t idx = GPOINTER_TO_SIZE(g_object_get_data(G_OBJECT(b), "sf-tab-idx"));
            switch_to_tab(static_cast<FilesWin *>(d), idx);
        }), fw);

        GtkGesture *mid = gtk_gesture_click_new();
        gtk_gesture_single_set_button(GTK_GESTURE_SINGLE(mid), 2);
        g_object_set_data(G_OBJECT(mid), "sf-tab-idx", GSIZE_TO_POINTER(i));
        g_signal_connect(mid, "pressed", G_CALLBACK(+[](GtkGestureClick *g, gint, double, double, gpointer d) {
            size_t idx = GPOINTER_TO_SIZE(g_object_get_data(G_OBJECT(g), "sf-tab-idx"));
            close_tab(static_cast<FilesWin *>(d), idx);
        }), fw);
        gtk_widget_add_controller(btn, GTK_EVENT_CONTROLLER(mid));

        GtkWidget *close_btn = gtk_button_new_from_icon_name("window-close-symbolic");
        gtk_button_set_has_frame(GTK_BUTTON(close_btn), FALSE);
        gtk_widget_add_css_class(close_btn, "sf-tab-close");
        gtk_widget_set_tooltip_text(close_btn, "关闭标签页 (Ctrl+W)");
        g_object_set_data(G_OBJECT(close_btn), "sf-tab-idx", GSIZE_TO_POINTER(i));
        g_signal_connect(close_btn, "clicked", G_CALLBACK(+[](GtkButton *b, gpointer d) {
            size_t idx = GPOINTER_TO_SIZE(g_object_get_data(G_OBJECT(b), "sf-tab-idx"));
            close_tab(static_cast<FilesWin *>(d), idx);
        }), fw);

        gtk_box_append(GTK_BOX(pill), btn);
        gtk_box_append(GTK_BOX(pill), close_btn);
        gtk_box_append(GTK_BOX(fw->tab_items_box), pill);
    }
}

void apply_view_mode_buttons(FilesWin *fw) {
    fw->syncing_view_buttons = true;
    int idx = fw->column_mode ? 2 : (fw->grid_mode ? 1 : 0);
    if (fw->view_mode_btns[idx]) {
        gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(fw->view_mode_btns[idx]), TRUE);
    }
    fw->syncing_view_buttons = false;
}

void switch_to_tab(FilesWin *fw, size_t idx) {
    if (!fw || idx >= fw->tabs.size()) return;
    if (idx == fw->active_tab) return;
    sync_active_tab_from_window(fw);
    fw->active_tab = idx;
    const TabState &t = fw->tabs[idx];
    fw->current_dir = t.dir;
    fw->history = t.history;
    fw->hist_idx = t.hist_idx;
    fw->grid_mode = t.grid_mode;
    fw->column_mode = t.column_mode;
    apply_view_mode_buttons(fw);
    if (fw->search_entry) {
        if (fw->search_timer) {
            g_source_remove(fw->search_timer);
            fw->search_timer = 0;
        }
        gtk_editable_set_text(GTK_EDITABLE(fw->search_entry), t.filter.c_str());
    }
    trim_columns(fw, 0);
    if (fw->column_mode && !is_computer_home(fw->current_dir)) {
        navigate_columns(fw, fw->current_dir);
    }
    fw->selected_path.clear();
    fw->selected_paths.clear();
    refresh_current_dir(fw);
    rebuild_tab_bar(fw);
}

void open_new_tab(FilesWin *fw, const fs::path &dir) {
    if (!fw) return;
    sync_active_tab_from_window(fw);
    fs::path target = dir.empty() ? fs::path(home_dir()) : dir;
    TabState next;
    next.dir = target;
    next.history = {target};
    next.hist_idx = 0;
    next.grid_mode = fw->grid_mode;
    next.column_mode = fw->column_mode;
    fw->tabs.push_back(std::move(next));
    switch_to_tab(fw, fw->tabs.size() - 1);
}

void close_tab(FilesWin *fw, size_t idx) {
    if (!fw || idx >= fw->tabs.size()) return;
    if (fw->tabs.size() <= 1) {
        if (fw->win) gtk_window_close(fw->win);
        return;
    }
    bool closing_active = (idx == fw->active_tab);
    fw->tabs.erase(fw->tabs.begin() + static_cast<std::ptrdiff_t>(idx));
    if (closing_active) {
        size_t next_idx = std::min(idx, fw->tabs.size() - 1);
        fw->active_tab = fw->tabs.size();  // force switch_to_tab reload
        switch_to_tab(fw, next_idx);
    } else {
        if (idx < fw->active_tab) --fw->active_tab;
        rebuild_tab_bar(fw);
    }
}

std::vector<fs::path> get_split_selected_paths(FilesWin *fw) {
    std::vector<fs::path> res;
    if (!fw || !fw->split.selection) return res;
    GtkSelectionModel *sel = GTK_SELECTION_MODEL(fw->split.selection);
    GtkBitset *bs = gtk_selection_model_get_selection(sel);
    if (!bs) return res;
    GtkBitsetIter iter{};
    guint pos = 0;
    if (gtk_bitset_iter_init_first(&iter, bs, &pos)) {
        do {
            auto *fobj = reinterpret_cast<_SpinelFileObj *>(g_list_model_get_item(G_LIST_MODEL(sel), pos));
            if (fobj) {
                if (fobj->item) res.push_back(fobj->item->path);
                g_object_unref(fobj);
            }
        } while (gtk_bitset_iter_next(&iter, &pos));
    }
    gtk_bitset_unref(bs);
    return res;
}

void refresh_split_pane(FilesWin *fw) {
    if (!fw || !fw->split.visible || !fw->split.store) return;
    if (fw->split.dir.empty() || is_computer_home(fw->split.dir)) {
        fw->split.dir = fs::path(home_dir());
    }
    if (fw->split.path_lbl) {
        std::string title = fw->split.dir.filename().string();
        if (title.empty()) title = fw->split.dir.string();
        gtk_label_set_text(GTK_LABEL(fw->split.path_lbl), title.c_str());
        gtk_widget_set_tooltip_text(fw->split.path_lbl, fw->split.dir.c_str());
    }
    if (fw->split.btn_back) {
        gtk_widget_set_sensitive(fw->split.btn_back, fw->split.hist_idx > 0);
    }
    if (fw->split.btn_up) {
        gtk_widget_set_sensitive(fw->split.btn_up,
                                 fw->split.dir.has_parent_path() && fw->split.dir.parent_path() != fw->split.dir);
    }

    uint64_t gen = ++fw->split.scan_gen;
    auto alive = fw->alive;
    fs::path dir = fw->split.dir;
    start_dir_scan_task(fw->split.scan_cancel, dir, [fw, alive, gen](DirScanResult res) {
        if (!alive->load() || fw->split.scan_gen != gen || !fw->split.store) return;
        fw->split.items = std::move(res.items);
        std::vector<gpointer> objs;
        objs.reserve(fw->split.items.size());
        for (const auto &it : fw->split.items) {
            if (!fw->show_hidden && !it.name.empty() && it.name.front() == '.') continue;
            objs.push_back(spinel_file_obj_new(it));
        }
        guint old_n = g_list_model_get_n_items(G_LIST_MODEL(fw->split.store));
        g_list_store_splice(fw->split.store, 0, old_n, objs.data(), static_cast<guint>(objs.size()));
        for (gpointer p : objs) g_object_unref(p);
    });
}

void navigate_split_pane(FilesWin *fw, const fs::path &dir, bool record_history) {
    if (!fw) return;
    std::error_code ec;
    fs::path clean = fs::weakly_canonical(dir, ec);
    if (ec || !fs::is_directory(clean, ec)) {
        clean = dir;
        if (!fs::is_directory(clean, ec)) return;
    }
    if (record_history) {
        if (fw->split.hist_idx >= 0 && fw->split.hist_idx < static_cast<int>(fw->split.history.size()) &&
            fw->split.history[fw->split.hist_idx] == clean) {
            refresh_split_pane(fw);
            return;
        }
        if (fw->split.hist_idx + 1 < static_cast<int>(fw->split.history.size())) {
            fw->split.history.resize(static_cast<size_t>(fw->split.hist_idx + 1));
        }
        fw->split.history.push_back(clean);
        fw->split.hist_idx = static_cast<int>(fw->split.history.size()) - 1;
    }
    fw->split.dir = clean;
    refresh_split_pane(fw);
}

void set_split_view_visible(FilesWin *fw, bool visible) {
    if (!fw || !fw->split.root) return;
    fw->split.visible = visible;
    gtk_widget_set_visible(fw->split.root, visible);
    if (fw->btn_split) {
        if (visible) gtk_widget_add_css_class(fw->btn_split, "is-on");
        else gtk_widget_remove_css_class(fw->btn_split, "is-on");
    }
    if (visible) {
        if (fw->split.dir.empty()) {
            fs::path start = is_computer_home(fw->current_dir) ? fs::path(home_dir()) : fw->current_dir;
            navigate_split_pane(fw, start, true);
        } else {
            refresh_split_pane(fw);
        }
        if (fw->split_paned) {
            int width = gtk_widget_get_width(fw->split_paned);
            if (width > 200) gtk_paned_set_position(GTK_PANED(fw->split_paned), width / 2);
        }
    }
}

void show_split_context_menu(FilesWin *fw, GtkWidget *anchor, double x, double y, const fs::path &item_path) {
    GtkWidget *pop = gtk_popover_new();
    gtk_widget_set_parent(pop, anchor);
    GdkRectangle rect{static_cast<int>(x), static_cast<int>(y), 1, 1};
    gtk_popover_set_pointing_to(GTK_POPOVER(pop), &rect);
    gtk_popover_set_has_arrow(GTK_POPOVER(pop), FALSE);

    GtkWidget *box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 2);
    gtk_widget_set_margin_top(box, 6);
    gtk_widget_set_margin_bottom(box, 6);
    gtk_widget_set_margin_start(box, 6);
    gtk_widget_set_margin_end(box, 6);

    auto add_btn = [&](const char *label, bool danger, std::function<void()> fn) {
        GtkWidget *b = gtk_button_new_with_label(label);
        gtk_button_set_has_frame(GTK_BUTTON(b), FALSE);
        gtk_widget_set_halign(b, GTK_ALIGN_FILL);
        gtk_widget_add_css_class(b, "sf-menu-item");
        if (danger) gtk_widget_add_css_class(b, "sf-menu-danger");
        if (GtkWidget *lbl = gtk_button_get_child(GTK_BUTTON(b))) {
            gtk_widget_set_halign(lbl, GTK_ALIGN_START);
        }
        auto *heap_fn = new std::function<void()>(std::move(fn));
        g_object_set_data_full(G_OBJECT(b), "sf-cb", heap_fn, +[](gpointer p) {
            delete static_cast<std::function<void()> *>(p);
        });
        g_signal_connect(b, "clicked", G_CALLBACK(+[](GtkButton *btn, gpointer p_pop) {
            gtk_popover_popdown(GTK_POPOVER(p_pop));
            auto *cb = static_cast<std::function<void()> *>(g_object_get_data(G_OBJECT(btn), "sf-cb"));
            if (cb && *cb) (*cb)();
        }), pop);
        gtk_box_append(GTK_BOX(box), b);
    };

    std::vector<fs::path> sel = get_split_selected_paths(fw);
    if (!item_path.empty() && std::find(sel.begin(), sel.end(), item_path) == sel.end()) {
        sel = {item_path};
    }

    if (!sel.empty()) {
        std::error_code ec;
        bool single_dir = (sel.size() == 1 && fs::is_directory(sel.front(), ec));
        if (single_dir) {
            fs::path p = sel.front();
            add_btn("在右侧打开", false, [fw, p]() { navigate_split_pane(fw, p, true); });
            add_btn("在左侧主窗格打开", false, [fw, p]() { navigate_to(fw, p, true); });
            add_btn("在新标签页中打开", false, [fw, p]() { open_new_tab(fw, p); });
        } else if (sel.size() == 1) {
            fs::path p = sel.front();
            add_btn("打开", false, [fw, p]() { open_item_action(fw, p); });
        }
        if (!is_computer_home(fw->current_dir) && !is_in_trash_dir(fw->current_dir)) {
            add_btn("复制到左侧窗格", false, [fw, sel]() {
                perform_transfer_to_dir(fw, sel, fw->current_dir, true);
            });
            add_btn("移动到左侧窗格", false, [fw, sel]() {
                perform_transfer_to_dir(fw, sel, fw->current_dir, false);
            });
        }
        add_btn("复制 (Ctrl+C)", false, [fw, sel]() { do_copy_files(fw, sel, false); });
        add_btn("剪切 (Ctrl+X)", false, [fw, sel]() { do_copy_files(fw, sel, true); });
        if (sel.size() == 1) {
            fs::path p = sel.front();
            add_btn("属性", false, [fw, p]() { show_properties(fw, p); });
        }
    } else {
        add_btn("同步左侧主目录", false, [fw]() {
            if (!is_computer_home(fw->current_dir)) navigate_split_pane(fw, fw->current_dir, true);
        });
        add_btn("在此打开终端", false, [fw]() { open_terminal_at(fw->split.dir); });
        add_btn("刷新右侧窗格", false, [fw]() { refresh_split_pane(fw); });
    }

    gtk_popover_set_child(GTK_POPOVER(pop), box);
    g_signal_connect(pop, "closed", G_CALLBACK(+[](GtkPopover *p, gpointer) {
        gtk_widget_unparent(GTK_WIDGET(p));
    }), nullptr);
    gtk_popover_popup(GTK_POPOVER(pop));
}

GtkWidget *build_split_pane(FilesWin *fw) {
    fw->split.root = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
    gtk_widget_add_css_class(fw->split.root, "sf-split-pane");
    gtk_widget_set_hexpand(fw->split.root, TRUE);
    gtk_widget_set_vexpand(fw->split.root, TRUE);
    gtk_widget_set_visible(fw->split.root, FALSE);

    GtkWidget *hdr = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 4);
    gtk_widget_add_css_class(hdr, "sf-split-header");

    fw->split.btn_back = file_tool_button("go-previous-symbolic", "右侧后退");
    fw->split.btn_up = file_tool_button("go-up-symbolic", "右侧上一级");
    g_signal_connect(fw->split.btn_back, "clicked", G_CALLBACK(+[](GtkButton *, gpointer d) {
        auto *w = static_cast<FilesWin *>(d);
        if (w->split.hist_idx > 0) navigate_split_pane(w, w->split.history[--w->split.hist_idx], false);
    }), fw);
    g_signal_connect(fw->split.btn_up, "clicked", G_CALLBACK(+[](GtkButton *, gpointer d) {
        auto *w = static_cast<FilesWin *>(d);
        if (w->split.dir.has_parent_path()) navigate_split_pane(w, w->split.dir.parent_path(), true);
    }), fw);

    fw->split.path_lbl = gtk_label_new("右侧窗格");
    gtk_widget_add_css_class(fw->split.path_lbl, "sf-split-path");
    gtk_widget_set_hexpand(fw->split.path_lbl, TRUE);
    gtk_label_set_xalign(GTK_LABEL(fw->split.path_lbl), 0.0f);
    gtk_label_set_ellipsize(GTK_LABEL(fw->split.path_lbl), PANGO_ELLIPSIZE_MIDDLE);
    gtk_widget_set_margin_start(fw->split.path_lbl, 6);

    GtkWidget *btn_sync = file_tool_button("object-flip-horizontal-symbolic", "同步左侧当前目录");
    g_signal_connect(btn_sync, "clicked", G_CALLBACK(+[](GtkButton *, gpointer d) {
        auto *w = static_cast<FilesWin *>(d);
        if (!is_computer_home(w->current_dir)) navigate_split_pane(w, w->current_dir, true);
    }), fw);

    GtkWidget *btn_close = file_tool_button("window-close-symbolic", "关闭双栏分屏 (F3)");
    g_signal_connect(btn_close, "clicked", G_CALLBACK(+[](GtkButton *, gpointer d) {
        set_split_view_visible(static_cast<FilesWin *>(d), false);
    }), fw);

    gtk_box_append(GTK_BOX(hdr), fw->split.btn_back);
    gtk_box_append(GTK_BOX(hdr), fw->split.btn_up);
    gtk_box_append(GTK_BOX(hdr), fw->split.path_lbl);
    gtk_box_append(GTK_BOX(hdr), btn_sync);
    gtk_box_append(GTK_BOX(hdr), btn_close);
    gtk_box_append(GTK_BOX(fw->split.root), hdr);

    fw->split.store = g_list_store_new(spinel_file_obj_get_type());
    fw->split.selection = gtk_multi_selection_new(G_LIST_MODEL(fw->split.store));

    GtkListItemFactory *fac = gtk_signal_list_item_factory_new();
    g_signal_connect(fac, "setup", G_CALLBACK(+[](GtkListItemFactory *, GtkListItem *li, gpointer d) {
        auto *win = static_cast<FilesWin *>(d);
        GtkWidget *row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
        gtk_widget_add_css_class(row, "sf-row");
        GtkWidget *ico = gtk_image_new();
        GtkWidget *name = gtk_label_new("");
        gtk_widget_set_hexpand(name, TRUE);
        gtk_label_set_xalign(GTK_LABEL(name), 0.0f);
        gtk_label_set_ellipsize(GTK_LABEL(name), PANGO_ELLIPSIZE_END);
        GtkWidget *sz = gtk_label_new("");
        gtk_widget_add_css_class(sz, "sf-muted");
        gtk_label_set_xalign(GTK_LABEL(sz), 1.0f);
        gtk_box_append(GTK_BOX(row), ico);
        gtk_box_append(GTK_BOX(row), name);
        gtk_box_append(GTK_BOX(row), sz);

        g_object_set_data(G_OBJECT(row), "sf-ico", ico);
        g_object_set_data(G_OBJECT(row), "sf-name", name);
        g_object_set_data(G_OBJECT(row), "sf-sz", sz);
        g_object_set_data(G_OBJECT(row), "sf-li", li);

        GtkGesture *click3 = gtk_gesture_click_new();
        gtk_gesture_single_set_button(GTK_GESTURE_SINGLE(click3), 3);
        g_signal_connect(click3, "pressed", G_CALLBACK(+[](GtkGestureClick *g, gint, gdouble x, gdouble y, gpointer wd) {
            auto *fwin = static_cast<FilesWin *>(wd);
            GtkWidget *w = gtk_event_controller_get_widget(GTK_EVENT_CONTROLLER(g));
            auto *item = static_cast<GtkListItem *>(g_object_get_data(G_OBJECT(w), "sf-li"));
            auto *fobj = item ? reinterpret_cast<_SpinelFileObj *>(gtk_list_item_get_item(item)) : nullptr;
            if (fobj && fobj->item) {
                guint pos = gtk_list_item_get_position(item);
                if (!gtk_selection_model_is_selected(GTK_SELECTION_MODEL(fwin->split.selection), pos)) {
                    gtk_selection_model_select_item(GTK_SELECTION_MODEL(fwin->split.selection), pos, TRUE);
                }
                gtk_gesture_set_state(GTK_GESTURE(g), GTK_EVENT_SEQUENCE_CLAIMED);
                show_split_context_menu(fwin, w, x, y, fobj->item->path);
            }
        }), win);
        gtk_widget_add_controller(row, GTK_EVENT_CONTROLLER(click3));

        GtkDragSource *drag = gtk_drag_source_new();
        gtk_drag_source_set_actions(drag, static_cast<GdkDragAction>(GDK_ACTION_MOVE | GDK_ACTION_COPY));
        g_signal_connect(drag, "prepare", G_CALLBACK(+[](GtkDragSource *src, double, double, gpointer wd) -> GdkContentProvider * {
            auto *fwin = static_cast<FilesWin *>(wd);
            GtkWidget *w = gtk_event_controller_get_widget(GTK_EVENT_CONTROLLER(src));
            auto *li_ptr = static_cast<GtkListItem *>(g_object_get_data(G_OBJECT(w), "sf-li"));
            auto *fobj = li_ptr ? reinterpret_cast<_SpinelFileObj *>(gtk_list_item_get_item(li_ptr)) : nullptr;
            if (!fobj || !fobj->item) return nullptr;
            std::vector<fs::path> drag_paths = get_split_selected_paths(fwin);
            if (std::find(drag_paths.begin(), drag_paths.end(), fobj->item->path) == drag_paths.end()) {
                drag_paths = {fobj->item->path};
            }
            std::string payload = encode_drag_paths(drag_paths);
            if (payload.empty()) return nullptr;
            return gdk_content_provider_new_typed(G_TYPE_STRING, payload.c_str());
        }), win);
        gtk_widget_add_controller(row, GTK_EVENT_CONTROLLER(drag));

        attach_dir_drop_target(row, win, [row]() {
            auto *li_ptr = static_cast<GtkListItem *>(g_object_get_data(G_OBJECT(row), "sf-li"));
            auto *fobj = li_ptr ? reinterpret_cast<_SpinelFileObj *>(gtk_list_item_get_item(li_ptr)) : nullptr;
            return (fobj && fobj->item && fobj->item->is_dir) ? fobj->item->path : fs::path{};
        });

        gtk_list_item_set_child(li, row);
    }), fw);

    g_signal_connect(fac, "bind", G_CALLBACK(+[](GtkListItemFactory *, GtkListItem *li, gpointer) {
        GtkWidget *row = gtk_list_item_get_child(li);
        auto *fobj = reinterpret_cast<_SpinelFileObj *>(gtk_list_item_get_item(li));
        if (!row || !fobj || !fobj->item) return;
        const DirItem &it = *fobj->item;
        FileBadge badge = classify_item(it);
        GtkWidget *ico = static_cast<GtkWidget *>(g_object_get_data(G_OBJECT(row), "sf-ico"));
        GtkWidget *name = static_cast<GtkWidget *>(g_object_get_data(G_OBJECT(row), "sf-name"));
        GtkWidget *sz = static_cast<GtkWidget *>(g_object_get_data(G_OBJECT(row), "sf-sz"));
        clear_badge_classes(ico);
        gtk_image_set_from_icon_name(GTK_IMAGE(ico), badge.icon_name);
        gtk_widget_add_css_class(ico, badge.css_class);
        gtk_label_set_text(GTK_LABEL(name), it.name.c_str());
        gtk_label_set_text(GTK_LABEL(sz), it.is_dir ? "文件夹" : format_size(it.size).c_str());
    }), nullptr);

    fw->split.list_view = gtk_list_view_new(GTK_SELECTION_MODEL(fw->split.selection), fac);
    gtk_widget_add_css_class(fw->split.list_view, "sf-listview");
    gtk_list_view_set_single_click_activate(GTK_LIST_VIEW(fw->split.list_view), FALSE);
    gtk_list_view_set_enable_rubberband(GTK_LIST_VIEW(fw->split.list_view), TRUE);
    g_signal_connect(fw->split.list_view, "activate", G_CALLBACK(+[](GtkListView *, guint pos, gpointer d) {
        auto *w = static_cast<FilesWin *>(d);
        auto *fobj = reinterpret_cast<_SpinelFileObj *>(g_list_model_get_item(G_LIST_MODEL(w->split.selection), pos));
        if (!fobj) return;
        if (fobj->item) {
            std::error_code ec;
            if (fobj->item->is_dir || fs::is_directory(fobj->item->path, ec)) {
                navigate_split_pane(w, fobj->item->path, true);
            } else {
                open_item_action(w, fobj->item->path);
            }
        }
        g_object_unref(fobj);
    }), fw);

    GtkWidget *scroll = gtk_scrolled_window_new();
    gtk_widget_set_hexpand(scroll, TRUE);
    gtk_widget_set_vexpand(scroll, TRUE);
    gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(scroll), GTK_POLICY_NEVER, GTK_POLICY_AUTOMATIC);
    gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(scroll), fw->split.list_view);
    attach_dir_drop_target(scroll, fw, [fw]() { return fw->split.dir; });

    GtkGesture *bg3 = gtk_gesture_click_new();
    gtk_gesture_single_set_button(GTK_GESTURE_SINGLE(bg3), 3);
    g_signal_connect(bg3, "pressed", G_CALLBACK(+[](GtkGestureClick *g, gint, gdouble x, gdouble y, gpointer d) {
        auto *w = static_cast<FilesWin *>(d);
        show_split_context_menu(w, gtk_event_controller_get_widget(GTK_EVENT_CONTROLLER(g)), x, y, {});
    }), fw);
    gtk_widget_add_controller(scroll, GTK_EVENT_CONTROLLER(bg3));

    gtk_box_append(GTK_BOX(fw->split.root), scroll);
    return fw->split.root;
}

gboolean on_key_pressed(GtkEventControllerKey *, guint keyval, guint, GdkModifierType state, gpointer d) {
    auto *fw = static_cast<FilesWin *>(d);
    bool ctrl = (state & GDK_CONTROL_MASK) != 0;
    bool shift = (state & GDK_SHIFT_MASK) != 0;

    GtkWidget *focus = gtk_window_get_focus(fw->win);
    if ((keyval == GDK_KEY_Return || keyval == GDK_KEY_KP_Enter) && (state & GDK_ALT_MASK) &&
        !ctrl && !shift && !(state & GDK_SUPER_MASK) && (!focus || !GTK_IS_EDITABLE(focus))) {
        auto paths = get_selected_paths(fw);
        auto target = paths.empty() ? fw->current_dir : paths.front();
        if (!is_computer_home(target)) show_properties(fw, target);
        return TRUE;
    }
    bool column_focused = fw->active_column && focus &&
        (focus == fw->active_column->view || gtk_widget_is_ancestor(focus, fw->active_column->view));
    if (fw->column_mode && column_focused && !ctrl && !shift &&
        !(state & (GDK_ALT_MASK | GDK_SUPER_MASK)) &&
        (keyval == GDK_KEY_Left || keyval == GDK_KEY_Right)) {
        auto it = std::find_if(fw->columns.begin(), fw->columns.end(), [fw](const auto &column) {
            return column.get() == fw->active_column;
        });
        if (it != fw->columns.end()) {
            if (keyval == GDK_KEY_Left) {
                if (it != fw->columns.begin()) focus_directory_column((*(it - 1)).get());
            } else {
                // Reconcile the selected folder before entering its child column.
                auto current = *it;
                size_t next = static_cast<size_t>(it - fw->columns.begin()) + 1;
                column_selection_changed(current.get());
                if (next < fw->columns.size()) focus_directory_column(fw->columns[next].get());
            }
            return TRUE;
        }
    }

    if (ctrl && (keyval == GDK_KEY_t || keyval == GDK_KEY_T)) {
        open_new_tab(fw, fw->current_dir);
        return TRUE;
    }
    if (ctrl && (keyval == GDK_KEY_w || keyval == GDK_KEY_W)) {
        close_tab(fw, fw->active_tab);
        return TRUE;
    }
    if (ctrl && (keyval == GDK_KEY_Tab || keyval == GDK_KEY_Page_Down)) {
        if (fw->tabs.size() > 1) {
            size_t next = shift
                ? ((fw->active_tab + fw->tabs.size() - 1) % fw->tabs.size())
                : ((fw->active_tab + 1) % fw->tabs.size());
            switch_to_tab(fw, next);
            return TRUE;
        }
    }
    if (ctrl && (keyval == GDK_KEY_ISO_Left_Tab || keyval == GDK_KEY_Page_Up)) {
        if (fw->tabs.size() > 1) {
            switch_to_tab(fw, (fw->active_tab + fw->tabs.size() - 1) % fw->tabs.size());
            return TRUE;
        }
    }
    if (ctrl && keyval >= GDK_KEY_1 && keyval <= GDK_KEY_9) {
        size_t idx = static_cast<size_t>(keyval - GDK_KEY_1);
        if (idx < fw->tabs.size()) {
            switch_to_tab(fw, idx);
            return TRUE;
        }
    }
    if (keyval == GDK_KEY_F3 && !ctrl && !shift) {
        set_split_view_visible(fw, !fw->split.visible);
        return TRUE;
    }
    if (ctrl && (keyval == GDK_KEY_h || keyval == GDK_KEY_H)) {
        fw->show_hidden = !fw->show_hidden;
        if (fw->show_hidden) gtk_widget_add_css_class(fw->btn_hidden, "is-on");
        else gtk_widget_remove_css_class(fw->btn_hidden, "is-on");
        apply_visible_filter(fw);
        return TRUE;
    }
    if (ctrl && (keyval == GDK_KEY_l || keyval == GDK_KEY_L)) {
        set_path_edit_mode(fw, !fw->path_edit_mode);
        return TRUE;
    }
    if (ctrl && (keyval == GDK_KEY_f || keyval == GDK_KEY_F)) {
        gtk_widget_grab_focus(fw->search_entry);
        return TRUE;
    }
    if (ctrl && shift && (keyval == GDK_KEY_N || keyval == GDK_KEY_n)) {
        do_create_folder(fw);
        return TRUE;
    }
    if (keyval == GDK_KEY_F2) {
        do_rename_selected(fw);
        return TRUE;
    }
    if (ctrl && (keyval == GDK_KEY_a || keyval == GDK_KEY_A) && !gtk_widget_has_focus(fw->search_entry) && !gtk_widget_has_focus(fw->path_entry)) {
        if (active_selection(fw)) gtk_selection_model_select_all(active_selection(fw));
        return TRUE;
    }
    if (ctrl && (keyval == GDK_KEY_c || keyval == GDK_KEY_C) && !gtk_widget_has_focus(fw->search_entry) && !gtk_widget_has_focus(fw->path_entry)) {
        auto sel = get_selected_paths(fw);
        do_copy_files(fw, sel, false);
        return TRUE;
    }
    if (ctrl && (keyval == GDK_KEY_x || keyval == GDK_KEY_X) && !gtk_widget_has_focus(fw->search_entry) && !gtk_widget_has_focus(fw->path_entry)) {
        auto sel = get_selected_paths(fw);
        do_copy_files(fw, sel, true);
        return TRUE;
    }
    if (ctrl && (keyval == GDK_KEY_v || keyval == GDK_KEY_V) && !gtk_widget_has_focus(fw->search_entry) && !gtk_widget_has_focus(fw->path_entry)) {
        do_paste(fw);
        return TRUE;
    }
    if (!ctrl && keyval == GDK_KEY_space && !gtk_widget_has_focus(fw->search_entry) && !gtk_widget_has_focus(fw->path_entry)) {
        auto sel = get_selected_paths(fw);
        fs::path target = !sel.empty() ? sel.front() : fw->selected_path;
        if (!target.empty()) {
            open_quick_look_win(fw, target);
            return TRUE;
        }
    }
    if (keyval == GDK_KEY_Delete && !gtk_widget_has_focus(fw->search_entry) && !gtk_widget_has_focus(fw->path_entry)) {
        do_delete_selected(fw, shift);
        return TRUE;
    }
    if (keyval == GDK_KEY_Escape) {
        if (fw->path_edit_mode) {
            set_path_edit_mode(fw, false);
            return TRUE;
        }
        if (!fw->selected_paths.empty() && active_selection(fw)) {
            gtk_selection_model_unselect_all(active_selection(fw));
            return TRUE;
        }
    }
    return FALSE;
}

void build_files_window(GtkApplication *app,
                        const fs::path &start_dir,
                        const fs::path &select_path,
                        bool pick_dir_mode = false,
                        std::string *pick_dir_out = nullptr) {
    auto *fw = new FilesWin();
    fw->app = app;
    fw->pick_dir_mode = pick_dir_mode;
    fw->pick_dir_out = pick_dir_out;
    GtkWindow *win = GTK_WINDOW(gtk_application_window_new(app));
    fw->win = win;
    gtk_window_set_default_size(win, pick_dir_mode ? 900 : 1020, pick_dir_mode ? 580 : 660);
    if (pick_dir_mode) gtk_window_set_title(win, "选择文件夹 — Spinel Files");
    gtk_window_set_icon_name(win, "spinel-files");
    gtk_widget_add_css_class(GTK_WIDGET(win), "sf-win");

    fw->root = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);

    // Top toolbar
    GtkWidget *bar = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
    gtk_widget_add_css_class(bar, "sf-toolbar");

    fw->btn_back = file_tool_button("go-previous-symbolic", "后退");
    fw->btn_fwd = file_tool_button("go-next-symbolic", "前进");
    fw->btn_up = file_tool_button("go-up-symbolic", "上一级");
    for (GtkWidget *b : {fw->btn_back, fw->btn_fwd, fw->btn_up}) {
        gtk_widget_add_css_class(b, "sf-tool-btn");
    }
    g_signal_connect(fw->btn_back, "clicked", G_CALLBACK(+[](GtkButton *, gpointer d) {
        auto *w = static_cast<FilesWin *>(d);
        if (w->hist_idx > 0) navigate_to(w, w->history[--w->hist_idx], false);
    }), fw);
    g_signal_connect(fw->btn_fwd, "clicked", G_CALLBACK(+[](GtkButton *, gpointer d) {
        auto *w = static_cast<FilesWin *>(d);
        if (w->hist_idx + 1 < static_cast<int>(w->history.size())) navigate_to(w, w->history[++w->hist_idx], false);
    }), fw);
    g_signal_connect(fw->btn_up, "clicked", G_CALLBACK(+[](GtkButton *, gpointer d) {
        auto *w = static_cast<FilesWin *>(d);
        if (w->current_dir.has_parent_path()) navigate_to(w, w->current_dir.parent_path(), true);
    }), fw);

    fw->crumb_box = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 4);
    fw->crumb_scroll = gtk_scrolled_window_new();
    gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(fw->crumb_scroll), GTK_POLICY_AUTOMATIC, GTK_POLICY_NEVER);
    gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(fw->crumb_scroll), fw->crumb_box);
    gtk_widget_set_hexpand(fw->crumb_scroll, TRUE);

    fw->path_entry = gtk_entry_new();
    gtk_widget_add_css_class(fw->path_entry, "sf-entry");
    gtk_widget_set_hexpand(fw->path_entry, TRUE);
    gtk_widget_set_visible(fw->path_entry, FALSE);
    g_signal_connect(fw->path_entry, "activate", G_CALLBACK(+[](GtkEntry *e, gpointer d) {
        auto *w = static_cast<FilesWin *>(d);
        std::string txt = trim_copy(gtk_editable_get_text(GTK_EDITABLE(e)));
        set_path_edit_mode(w, false);
        if (txt == "此电脑" || to_lower_copy(txt) == "computer" || txt == computer_home_path().string()) {
            navigate_to(w, computer_home_path(), true);
        } else if (is_supported_network_uri(txt)) {
            auto alive = w->alive;
            mount_network_uri_async(w->win, GTK_LABEL(w->status_label), txt, "", "", true,
                [w, alive](const fs::path &mp) {
                    if (alive->load()) navigate_to(w, mp, true);
                });
        } else if (!txt.empty()) {
            navigate_to(w, fs::path(txt), true);
        }
    }), fw);

    fw->btn_path_edit = gtk_button_new_from_icon_name("document-edit-symbolic");
    gtk_widget_add_css_class(fw->btn_path_edit, "sf-tool-btn");
    gtk_widget_set_tooltip_text(fw->btn_path_edit, "编辑路径 (Ctrl+L)");
    g_signal_connect(fw->btn_path_edit, "clicked", G_CALLBACK(+[](GtkButton *, gpointer d) {
        auto *w = static_cast<FilesWin *>(d);
        set_path_edit_mode(w, !w->path_edit_mode);
    }), fw);

    fw->search_entry = gtk_entry_new();
    gtk_entry_set_placeholder_text(GTK_ENTRY(fw->search_entry), "筛选当前目录或驱动器...");
    gtk_widget_add_css_class(fw->search_entry, "sf-entry");
    gtk_widget_set_size_request(fw->search_entry, 170, -1);
    g_signal_connect(fw->search_entry, "changed", G_CALLBACK(+[](GtkEditable *, gpointer d) {
        auto *w = static_cast<FilesWin *>(d);
        if (w->search_timer) g_source_remove(w->search_timer);
        w->search_timer = g_timeout_add(50, +[](gpointer wd) -> gboolean {
            auto *win = static_cast<FilesWin *>(wd);
            win->search_timer = 0;
            if (is_computer_home(win->current_dir)) rebuild_home_view(win);
            else apply_visible_filter(win);
            return G_SOURCE_REMOVE;
        }, w);
    }), fw);

    fw->btn_new_dir = file_tool_button("folder-new-symbolic", "新建文件夹 (Ctrl+Shift+N)");
    gtk_widget_add_css_class(fw->btn_new_dir, "sf-tool-btn");
    g_signal_connect(fw->btn_new_dir, "clicked", G_CALLBACK(+[](GtkButton *, gpointer d) {
        do_create_folder(static_cast<FilesWin *>(d));
    }), fw);

    fw->btn_hidden = file_tool_button("view-reveal-symbolic", "显示或隐藏隐藏文件 (Ctrl+H)");
    gtk_widget_add_css_class(fw->btn_hidden, "sf-tool-btn");
    g_signal_connect(fw->btn_hidden, "clicked", G_CALLBACK(+[](GtkButton *, gpointer d) {
        auto *w = static_cast<FilesWin *>(d);
        w->show_hidden = !w->show_hidden;
        if (w->show_hidden) gtk_widget_add_css_class(w->btn_hidden, "is-on");
        else gtk_widget_remove_css_class(w->btn_hidden, "is-on");
        apply_visible_filter(w);
    }), fw);

    fw->btn_view_mode = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0);
    gtk_widget_add_css_class(fw->btn_view_mode, "linked");
    const char *view_icons[] = {"view-list-symbolic", "view-grid-symbolic", "view-dual-symbolic"};
    const char *view_labels[] = {"列表视图", "网格视图", "分栏视图"};
    GtkToggleButton *first_view = nullptr;
    for (guint i = 0; i < 3; ++i) {
        GtkWidget *button = gtk_toggle_button_new();
        gtk_button_set_icon_name(GTK_BUTTON(button), view_icons[i]);
        gtk_widget_add_css_class(button, "sf-tool-btn");
        gtk_widget_set_tooltip_text(button, view_labels[i]);
        gtk_accessible_update_property(GTK_ACCESSIBLE(button), GTK_ACCESSIBLE_PROPERTY_LABEL, view_labels[i], -1);
        if (first_view) gtk_toggle_button_set_group(GTK_TOGGLE_BUTTON(button), first_view);
        else first_view = GTK_TOGGLE_BUTTON(button);
        gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(button), i == 2);
        g_object_set_data(G_OBJECT(button), "sf-view-index", GUINT_TO_POINTER(i));
        fw->view_mode_btns[i] = button;
        g_signal_connect(button, "toggled", G_CALLBACK(+[](GtkToggleButton *button, gpointer data) {
            if (!gtk_toggle_button_get_active(button)) return;
            auto *w = static_cast<FilesWin *>(data);
            if (w->syncing_view_buttons) return;
            guint selected = GPOINTER_TO_UINT(g_object_get_data(G_OBJECT(button), "sf-view-index"));
            w->grid_mode = selected == 1;
            w->column_mode = selected == 2;
            if (w->column_mode && !is_computer_home(w->current_dir)) navigate_columns(w, w->current_dir);
            else trim_columns(w, 0);
            refresh_current_dir(w);
        }), fw);
        gtk_box_append(GTK_BOX(fw->btn_view_mode), button);
    }

    fw->btn_restore_trash = file_tool_button("edit-undo-symbolic", "还原选中的回收站项目");
    gtk_widget_add_css_class(fw->btn_restore_trash, "sf-tool-btn");
    gtk_widget_set_visible(fw->btn_restore_trash, FALSE);
    g_signal_connect(fw->btn_restore_trash, "clicked", G_CALLBACK(+[](GtkButton *, gpointer d) {
        auto *w = static_cast<FilesWin *>(d);
        do_restore_from_trash(w, get_selected_paths(w));
    }), fw);

    fw->btn_empty_trash = file_tool_button("user-trash-symbolic", "清空回收站");
    gtk_widget_add_css_class(fw->btn_empty_trash, "sf-tool-danger");
    gtk_widget_set_visible(fw->btn_empty_trash, FALSE);
    g_signal_connect(fw->btn_empty_trash, "clicked", G_CALLBACK(+[](GtkButton *, gpointer d) {
        do_empty_trash(static_cast<FilesWin *>(d));
    }), fw);

    fw->btn_new_tab = file_tool_button("tab-new-symbolic", "新建标签页 (Ctrl+T)");
    g_signal_connect(fw->btn_new_tab, "clicked", G_CALLBACK(+[](GtkButton *, gpointer d) {
        auto *w = static_cast<FilesWin *>(d);
        open_new_tab(w, w->current_dir);
    }), fw);

    fw->btn_split = file_tool_button("view-paged-symbolic", "双栏分屏对比与拖拽 (F3)");
    g_signal_connect(fw->btn_split, "clicked", G_CALLBACK(+[](GtkButton *, gpointer d) {
        auto *w = static_cast<FilesWin *>(d);
        set_split_view_visible(w, !w->split.visible);
    }), fw);

    GtkWidget *term_btn = file_tool_button("utilities-terminal-symbolic", "在当前文件夹打开终端");
    gtk_widget_add_css_class(term_btn, "sf-tool-btn");
    g_signal_connect(term_btn, "clicked", G_CALLBACK(+[](GtkButton *, gpointer d) {
        open_terminal_at(static_cast<FilesWin *>(d)->current_dir);
    }), fw);

    for (GtkWidget *w : {fw->btn_back, fw->btn_fwd, fw->btn_up, fw->crumb_scroll, fw->path_entry,
                         fw->btn_path_edit, fw->search_entry, fw->btn_restore_trash, fw->btn_empty_trash,
                         fw->btn_new_dir, fw->btn_hidden, fw->btn_view_mode, fw->btn_split,
                         fw->btn_new_tab, term_btn}) {
        gtk_box_append(GTK_BOX(bar), w);
    }

    // Tab strip (revealed automatically when tabs.size() > 1)
    fw->tab_bar = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
    gtk_widget_add_css_class(fw->tab_bar, "sf-tabbar");
    gtk_widget_set_visible(fw->tab_bar, FALSE);
    GtkWidget *tab_scroll = gtk_scrolled_window_new();
    gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(tab_scroll), GTK_POLICY_AUTOMATIC, GTK_POLICY_NEVER);
    gtk_widget_set_hexpand(tab_scroll, TRUE);
    fw->tab_items_box = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 4);
    gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(tab_scroll), fw->tab_items_box);
    GtkWidget *tab_plus = file_tool_button("list-add-symbolic", "新建标签页 (Ctrl+T)");
    g_signal_connect(tab_plus, "clicked", G_CALLBACK(+[](GtkButton *, gpointer d) {
        auto *w = static_cast<FilesWin *>(d);
        open_new_tab(w, w->current_dir);
    }), fw);
    gtk_box_append(GTK_BOX(fw->tab_bar), tab_scroll);
    gtk_box_append(GTK_BOX(fw->tab_bar), tab_plus);

    // Body split: sidebar + virtualized views
    GtkWidget *body = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0);
    gtk_widget_set_vexpand(body, TRUE);

    GtkWidget *sidebar = gtk_box_new(GTK_ORIENTATION_VERTICAL, 4);
    gtk_widget_add_css_class(sidebar, "sf-sidebar");
    gtk_widget_set_hexpand(sidebar, FALSE);
    gtk_widget_set_size_request(sidebar, 204, -1);

    GtkWidget *places_lbl = gtk_label_new("常用位置");
    gtk_widget_add_css_class(places_lbl, "sf-side-title");
    gtk_widget_set_halign(places_lbl, GTK_ALIGN_START);
    fw->places_box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 2);

    GtkWidget *drives_lbl = gtk_label_new("外置盘与挂载点");
    gtk_widget_add_css_class(drives_lbl, "sf-side-title");
    gtk_widget_set_halign(drives_lbl, GTK_ALIGN_START);
    fw->drives_box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 2);

    GtkWidget *net_lbl = gtk_label_new("网络位置");
    gtk_widget_add_css_class(net_lbl, "sf-side-title");
    gtk_widget_set_halign(net_lbl, GTK_ALIGN_START);
    fw->network_box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 2);

    // Block child hexpand propagation (external drive rows) so sidebar stays ~212px wide.
    GtkWidget *side_scroll = gtk_scrolled_window_new();
    gtk_widget_set_hexpand(side_scroll, FALSE);
    gtk_widget_set_size_request(side_scroll, 212, -1);
    gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(side_scroll), GTK_POLICY_NEVER, GTK_POLICY_AUTOMATIC);
    gtk_scrolled_window_set_propagate_natural_width(GTK_SCROLLED_WINDOW(side_scroll), FALSE);
    gtk_scrolled_window_set_max_content_width(GTK_SCROLLED_WINDOW(side_scroll), 216);
    gtk_box_append(GTK_BOX(sidebar), places_lbl);
    gtk_box_append(GTK_BOX(sidebar), fw->places_box);
    gtk_box_append(GTK_BOX(sidebar), drives_lbl);
    gtk_box_append(GTK_BOX(sidebar), fw->drives_box);
    gtk_box_append(GTK_BOX(sidebar), net_lbl);
    gtk_box_append(GTK_BOX(sidebar), fw->network_box);
    gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(side_scroll), sidebar);

    fw->store = g_list_store_new(spinel_file_obj_get_type());
    fw->selection = gtk_multi_selection_new(G_LIST_MODEL(fw->store));  // takes ref to store

    g_signal_connect(fw->selection, "selection-changed", G_CALLBACK(+[](GtkSelectionModel *, guint, guint, gpointer d) {
        auto *w = static_cast<FilesWin *>(d);
        sync_selection_cache(w);
        update_status_bar(w);
    }), fw);

    GtkListItemFactory *list_fac = create_item_factory(fw, false);
    fw->list_view = gtk_list_view_new(GTK_SELECTION_MODEL(g_object_ref(fw->selection)), list_fac);
    gtk_widget_add_css_class(fw->list_view, "sf-listview");
    gtk_list_view_set_single_click_activate(GTK_LIST_VIEW(fw->list_view), FALSE);
    gtk_list_view_set_enable_rubberband(GTK_LIST_VIEW(fw->list_view), TRUE);
    g_signal_connect(fw->list_view, "activate", G_CALLBACK(+[](GtkListView *, guint pos, gpointer d) {
        auto *w = static_cast<FilesWin *>(d);
        auto *fobj = reinterpret_cast<_SpinelFileObj *>(g_list_model_get_item(G_LIST_MODEL(w->selection), pos));
        if (fobj) {
            if (fobj->item) open_item_action(w, fobj->item->path);
            g_object_unref(fobj);
        }
    }), fw);

    GtkListItemFactory *grid_fac = create_item_factory(fw, true);
    fw->grid_view = gtk_grid_view_new(GTK_SELECTION_MODEL(fw->selection), grid_fac);  // takes final ref to selection
    gtk_widget_add_css_class(fw->grid_view, "sf-gridview");
    gtk_grid_view_set_single_click_activate(GTK_GRID_VIEW(fw->grid_view), FALSE);
    gtk_grid_view_set_enable_rubberband(GTK_GRID_VIEW(fw->grid_view), TRUE);
    gtk_grid_view_set_max_columns(GTK_GRID_VIEW(fw->grid_view), 10);
    g_signal_connect(fw->grid_view, "activate", G_CALLBACK(+[](GtkGridView *, guint pos, gpointer d) {
        auto *w = static_cast<FilesWin *>(d);
        auto *fobj = reinterpret_cast<_SpinelFileObj *>(g_list_model_get_item(G_LIST_MODEL(w->selection), pos));
        if (fobj) {
            if (fobj->item) open_item_action(w, fobj->item->path);
            g_object_unref(fobj);
        }
    }), fw);

    fw->home_box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 16);
    gtk_widget_add_css_class(fw->home_box, "sf-home-wrap");
    gtk_widget_set_hexpand(fw->home_box, TRUE);

    fw->columns_box = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0);
    fw->columns_scroll = gtk_scrolled_window_new();
    gtk_widget_set_vexpand(fw->columns_scroll, TRUE);
    gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(fw->columns_scroll), GTK_POLICY_AUTOMATIC, GTK_POLICY_NEVER);
    gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(fw->columns_scroll), fw->columns_box);
    g_signal_connect(gtk_scrolled_window_get_hadjustment(GTK_SCROLLED_WINDOW(fw->columns_scroll)),
                     "changed", G_CALLBACK(+[](GtkAdjustment *adjustment, gpointer) {
        gtk_adjustment_set_value(adjustment, gtk_adjustment_get_upper(adjustment) -
                                            gtk_adjustment_get_page_size(adjustment));
    }), nullptr);

    fw->view_stack = gtk_stack_new();
    gtk_stack_set_transition_type(GTK_STACK(fw->view_stack), GTK_STACK_TRANSITION_TYPE_NONE);
    gtk_stack_set_hhomogeneous(GTK_STACK(fw->view_stack), FALSE);
    gtk_stack_set_vhomogeneous(GTK_STACK(fw->view_stack), FALSE);
    gtk_stack_add_named(GTK_STACK(fw->view_stack), fw->columns_scroll, "columns");
    gtk_stack_add_named(GTK_STACK(fw->view_stack), fw->home_box, "home");
    gtk_stack_add_named(GTK_STACK(fw->view_stack), fw->list_view, "list");
    gtk_stack_add_named(GTK_STACK(fw->view_stack), fw->grid_view, "grid");

    fw->content_scroll = gtk_scrolled_window_new();
    gtk_widget_set_hexpand(fw->content_scroll, TRUE);
    gtk_widget_set_vexpand(fw->content_scroll, TRUE);
    gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(fw->content_scroll), fw->view_stack);

    GtkGesture *bg_click = gtk_gesture_click_new();
    gtk_gesture_single_set_button(GTK_GESTURE_SINGLE(bg_click), 3);
    g_signal_connect(bg_click, "pressed", G_CALLBACK(+[](GtkGestureClick *g, gint, gdouble x, gdouble y, gpointer d) {
        auto *w = static_cast<FilesWin *>(d);
        show_context_menu(w, gtk_event_controller_get_widget(GTK_EVENT_CONTROLLER(g)), x, y, fs::path{});
    }), fw);
    gtk_widget_add_controller(fw->content_scroll, GTK_EVENT_CONTROLLER(bg_click));

    gtk_box_append(GTK_BOX(body), side_scroll);
    fw->split_paned = gtk_paned_new(GTK_ORIENTATION_HORIZONTAL);
    gtk_widget_add_css_class(fw->split_paned, "sf-paned");
    gtk_widget_set_hexpand(fw->split_paned, TRUE);
    gtk_widget_set_vexpand(fw->split_paned, TRUE);
    gtk_paned_set_start_child(GTK_PANED(fw->split_paned), fw->content_scroll);
    gtk_paned_set_resize_start_child(GTK_PANED(fw->split_paned), TRUE);
    gtk_paned_set_shrink_start_child(GTK_PANED(fw->split_paned), FALSE);
    gtk_paned_set_end_child(GTK_PANED(fw->split_paned), build_split_pane(fw));
    gtk_paned_set_resize_end_child(GTK_PANED(fw->split_paned), TRUE);
    gtk_paned_set_shrink_end_child(GTK_PANED(fw->split_paned), FALSE);
    attach_dir_drop_target(fw->content_scroll, fw, [fw]() {
        return is_computer_home(fw->current_dir) ? fs::path{} : fw->current_dir;
    });
    gtk_box_append(GTK_BOX(body), fw->split_paned);

    fw->status_label = gtk_label_new("");
    gtk_widget_add_css_class(fw->status_label, "sf-status");
    gtk_widget_set_halign(fw->status_label, GTK_ALIGN_FILL);
    gtk_label_set_xalign(GTK_LABEL(fw->status_label), 0.0f);

    gtk_box_append(GTK_BOX(fw->root), bar);
    gtk_box_append(GTK_BOX(fw->root), fw->tab_bar);
    gtk_box_append(GTK_BOX(fw->root), body);
    gtk_box_append(GTK_BOX(fw->root), fw->status_label);
    if (pick_dir_mode) {
        GtkWidget *pick_bar = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 10);
        gtk_widget_add_css_class(pick_bar, "sf-toolbar");
        gtk_widget_set_margin_top(pick_bar, 2);
        gtk_widget_set_margin_bottom(pick_bar, 4);
        gtk_widget_set_margin_start(pick_bar, 6);
        gtk_widget_set_margin_end(pick_bar, 6);

        fw->pick_label = gtk_label_new(("将选择文件夹: " + start_dir.string()).c_str());
        gtk_widget_set_hexpand(fw->pick_label, TRUE);
        gtk_widget_set_halign(fw->pick_label, GTK_ALIGN_START);
        gtk_label_set_ellipsize(GTK_LABEL(fw->pick_label), PANGO_ELLIPSIZE_MIDDLE);

        GtkWidget *btn_cancel = gtk_button_new_with_label("取消");
        gtk_widget_add_css_class(btn_cancel, "sf-tool-btn");
        g_signal_connect(btn_cancel, "clicked", G_CALLBACK(+[](GtkButton *, gpointer d) {
            auto *w = static_cast<FilesWin *>(d);
            if (w && w->win) gtk_window_close(w->win);
        }), fw);

        GtkWidget *btn_pick = gtk_button_new_with_label("选择此文件夹");
        gtk_widget_add_css_class(btn_pick, "sf-tool-btn");
        gtk_widget_add_css_class(btn_pick, "suggested-action");
        g_signal_connect(btn_pick, "clicked", G_CALLBACK(+[](GtkButton *, gpointer d) {
            auto *w = static_cast<FilesWin *>(d);
            if (!w) return;
            std::error_code ec;
            fs::path chosen = w->current_dir;
            if (!w->selected_path.empty() && fs::is_directory(w->selected_path, ec)) {
                chosen = w->selected_path;
            }
            if (w->pick_dir_out) *w->pick_dir_out = chosen.string();
            if (w->win) gtk_window_close(w->win);
        }), fw);

        gtk_box_append(GTK_BOX(pick_bar), fw->pick_label);
        gtk_box_append(GTK_BOX(pick_bar), btn_cancel);
        gtk_box_append(GTK_BOX(pick_bar), btn_pick);
        gtk_box_append(GTK_BOX(fw->root), pick_bar);
    }
    gtk_window_set_child(win, fw->root);

    bind_files_window_theme(win);

    GtkEventController *key_ctl = gtk_event_controller_key_new();
    gtk_event_controller_set_propagation_phase(key_ctl, GTK_PHASE_CAPTURE);
    g_signal_connect(key_ctl, "key-pressed", G_CALLBACK(on_key_pressed), fw);
    gtk_widget_add_controller(GTK_WIDGET(win), key_ctl);

    g_signal_connect(win, "destroy", G_CALLBACK(+[](GtkWidget *, gpointer d) {
        auto *w = static_cast<FilesWin *>(d);
        w->alive->store(false);
        if (w->paste_cancel) {
            g_cancellable_cancel(w->paste_cancel);
            g_clear_object(&w->paste_cancel);
        }
        ++(*w->scan_gen);
        if (w->scan_cancel) {
            g_cancellable_cancel(w->scan_cancel);
            g_clear_object(&w->scan_cancel);
        }
        if (w->split.scan_cancel) {
            g_cancellable_cancel(w->split.scan_cancel);
            g_clear_object(&w->split.scan_cancel);
        }
        if (w->search_timer) g_source_remove(w->search_timer);
        close_quick_look_win(w);
        for (auto &kv : w->thumb_cache) {
            if (kv.second) g_object_unref(kv.second);
        }
        w->thumb_cache.clear();
        w->thumb_lru.clear();
        w->thumb_inflight.clear();
        delete w;
    }), fw);

    fw->tabs.push_back(TabState{start_dir, {}, -1, fw->grid_mode, fw->column_mode, ""});
    fw->active_tab = 0;
    fw->pending_select = select_path;
    navigate_to(fw, start_dir, true);
    gtk_window_present(win);
}

struct StartLaunchTarget {
    fs::path dir;
    fs::path select_item;
};

StartLaunchTarget resolve_start_target(int argc, char **argv) {
    StartLaunchTarget res{computer_home_path(), {}};
    int arg_idx = 1;
    if (argc >= 3 && argv[1] && std::string_view(argv[1]) == "--") {
        arg_idx = 2;
    }
    if (argc > arg_idx && argv[arg_idx] && *argv[arg_idx]) {
        std::string arg = argv[arg_idx];
        if (arg.rfind("file://", 0) == 0) {
            g_autofree char *decoded = g_filename_from_uri(arg.c_str(), nullptr, nullptr);
            if (decoded && *decoded) arg = decoded;
            else arg = arg.substr(7);
        }
        fs::path p(arg);
        std::error_code ec;
        if (fs::is_directory(p, ec)) {
            res.dir = p;
        } else if (fs::exists(p, ec) && p.has_parent_path()) {
            res.dir = p.parent_path();
            res.select_item = p;
        }
    }
    return res;
}

std::string resolve_self_files_bin() {
    std::error_code ec;
    fs::path exe = fs::read_symlink("/proc/self/exe", ec);
    if (!exe.empty() && fs::exists(exe, ec)) return exe.string();
    return has_executable("spinel-files") ? "spinel-files" : "/usr/local/bin/spinel-files";
}

struct Fm1DbusState {
    GMainLoop *loop = nullptr;
    guint reg_id = 0;
    guint name_id = 0;
    guint idle_quit_timer = 0;
    GDBusNodeInfo *introspection = nullptr;
};

void reset_fm1_idle_timer(Fm1DbusState *st) {
    if (!st) return;
    if (st->idle_quit_timer) g_source_remove(st->idle_quit_timer);
    st->idle_quit_timer = g_timeout_add_seconds(60, +[](gpointer d) -> gboolean {
        auto *s = static_cast<Fm1DbusState *>(d);
        s->idle_quit_timer = 0;
        if (s->loop) g_main_loop_quit(s->loop);
        return G_SOURCE_REMOVE;
    }, st);
}

int run_file_manager1_service() {
    static const char kFm1Xml[] =
        "<node>"
        "  <interface name='org.freedesktop.FileManager1'>"
        "    <method name='ShowFolders'>"
        "      <arg type='as' name='URIs' direction='in'/>"
        "      <arg type='s' name='StartupId' direction='in'/>"
        "    </method>"
        "    <method name='ShowItems'>"
        "      <arg type='as' name='URIs' direction='in'/>"
        "      <arg type='s' name='StartupId' direction='in'/>"
        "    </method>"
        "    <method name='ShowItemProperties'>"
        "      <arg type='as' name='URIs' direction='in'/>"
        "      <arg type='s' name='StartupId' direction='in'/>"
        "    </method>"
        "  </interface>"
        "</node>";

    Fm1DbusState st;
    st.loop = g_main_loop_new(nullptr, FALSE);
    st.introspection = g_dbus_node_info_new_for_xml(kFm1Xml, nullptr);

    static const GDBusInterfaceVTable kVTable = {
        +[](GDBusConnection *, const gchar *, const gchar *, const gchar *, const gchar *method_name,
            GVariant *parameters, GDBusMethodInvocation *invocation, gpointer user_data) {
            auto *s = static_cast<Fm1DbusState *>(user_data);
            reset_fm1_idle_timer(s);

            std::string method = method_name ? method_name : "";
            GVariantIter *iter = nullptr;
            const gchar *startup_id = nullptr;
            g_variant_get(parameters, "(as&s)", &iter, &startup_id);

            std::vector<std::string> targets;
            if (iter) {
                gchar *uri = nullptr;
                while (g_variant_iter_next(iter, "s", &uri)) {
                    if (uri && *uri) {
                        g_autofree gchar *path = g_filename_from_uri(uri, nullptr, nullptr);
                        if (path && *path) {
                            targets.emplace_back(path);
                        } else if (uri[0] == '/') {
                            targets.emplace_back(uri);
                        }
                    }
                    g_free(uri);
                }
                g_variant_iter_free(iter);
            }

            std::string bin = resolve_self_files_bin();
            if (targets.empty()) {
                spawn_argv_detached({bin});
            } else {
                const std::string &first = targets[0];
                if (method == "ShowFolders") {
                    std::error_code ec;
                    fs::path p(first);
                    fs::path open_dir = fs::is_directory(p, ec) ? p : (p.has_parent_path() ? p.parent_path() : fs::path(home_dir()));
                    spawn_argv_detached({bin, "--", open_dir.string()});
                } else {
                    // ShowItems / ShowItemProperties: spinel-files opens parent dir and highlights exact file
                    spawn_argv_detached({bin, "--", first});
                }
            }
            g_dbus_method_invocation_return_value(invocation, nullptr);
        },
        nullptr, nullptr, {nullptr}
    };

    st.name_id = g_bus_own_name(
        G_BUS_TYPE_SESSION,
        "org.freedesktop.FileManager1",
        G_BUS_NAME_OWNER_FLAGS_REPLACE,
        +[](GDBusConnection *conn, const gchar *, gpointer d) {
            auto *s = static_cast<Fm1DbusState *>(d);
            if (s->introspection && s->introspection->interfaces && s->introspection->interfaces[0]) {
                s->reg_id = g_dbus_connection_register_object(
                    conn, "/org/freedesktop/FileManager1", s->introspection->interfaces[0],
                    &kVTable, s, nullptr, nullptr);
            }
            reset_fm1_idle_timer(s);
        },
        nullptr,
        +[](GDBusConnection *, const gchar *, gpointer d) {
            auto *s = static_cast<Fm1DbusState *>(d);
            if (s->loop) g_main_loop_quit(s->loop);
        },
        &st, nullptr);

    g_main_loop_run(st.loop);
    if (st.idle_quit_timer) g_source_remove(st.idle_quit_timer);
    if (st.name_id) g_bus_unown_name(st.name_id);
    if (st.introspection) g_dbus_node_info_unref(st.introspection);
    g_main_loop_unref(st.loop);
    return 0;
}

}  // namespace

int main(int argc, char **argv) {
    if (argc >= 2 && argv[1] && std::string(argv[1]) == "--file-manager1") {
        return run_file_manager1_service();
    }

    ensure_display_env();
    if (argc >= 2 && (std::string_view(argv[1]) == "--windows-runtime" || std::string_view(argv[1]) == "--windows-runtime-run"))
        return run_windows_runtime_dialog(argc >= 3 ? fs::path(argv[2]) : fs::path{}, std::string_view(argv[1]) == "--windows-runtime-run");
    if (argc == 3 && std::string_view(argv[1]) == "--run-wine") {
        return run_external_wine(argv[2]);
    }
    const char *wlr = std::getenv("WLR_RENDERER");
    if (wlr && std::string(wlr) == "pixman") {
        setenv("GSK_RENDERER", "cairo", 1);
    } else {
        setenv("GSK_RENDERER", "gl", 0);
    }

    if (argc >= 2 && std::string_view(argv[1]) == "--windows-apps") {
        g_autoptr(GtkApplication) app = gtk_application_new("org.spinelos.WindowsApps", G_APPLICATION_DEFAULT_FLAGS);
        g_signal_connect(app, "activate", G_CALLBACK(+[](GtkApplication *gapp, gpointer) {
            show_windows_apps_window(gapp);
        }), nullptr);
        return g_application_run(G_APPLICATION(app), 0, nullptr);
    }

    if (argc >= 2 && std::string_view(argv[1]) == "--linux-apps") {
        g_autoptr(GtkApplication) app = gtk_application_new("org.spinelos.LinuxApps", G_APPLICATION_DEFAULT_FLAGS);
        g_signal_connect(app, "activate", G_CALLBACK(+[](GtkApplication *gapp, gpointer) {
            show_linux_pkgs_window(gapp);
        }), nullptr);
        return g_application_run(G_APPLICATION(app), 0, nullptr);
    }

    if (argc >= 3 && std::string_view(argv[1]) == "--install-pkg" && argv[2] && *argv[2]) {
        std::string pkg_arg = argv[2];
        if (pkg_arg.rfind("file://", 0) == 0) {
            g_autofree char *decoded = g_filename_from_uri(pkg_arg.c_str(), nullptr, nullptr);
            if (decoded && *decoded) pkg_arg = decoded;
        }
        g_autoptr(GtkApplication) app = gtk_application_new("org.spinelos.PkgInstall", G_APPLICATION_NON_UNIQUE);
        g_signal_connect(app, "activate", G_CALLBACK(+[](GtkApplication *gapp, gpointer d) {
            show_linux_pkg_install_window(gapp, *static_cast<std::string *>(d));
        }), &pkg_arg);
        return g_application_run(G_APPLICATION(app), 0, nullptr);
    }

    if (argc >= 2 && std::string_view(argv[1]) == "--pick-dir") {
        fs::path start(argc >= 3 && argv[2] && *argv[2] ? argv[2] : home_dir());
        std::error_code ec;
        if (!fs::is_directory(start, ec)) start = fs::path(home_dir());
        struct PickCtx {
            fs::path start;
            std::string chosen;
        } ctx{start, ""};
        GtkApplication *app = gtk_application_new("org.spinelos.files.picker", G_APPLICATION_NON_UNIQUE);
        g_signal_connect(app, "activate", G_CALLBACK(+[](GtkApplication *gapp, gpointer d) {
            auto *c = static_cast<PickCtx *>(d);
            build_files_window(gapp, c->start, {}, true, &c->chosen);
        }), &ctx);
        g_application_run(G_APPLICATION(app), 0, nullptr);
        g_object_unref(app);
        if (ctx.chosen.empty()) return 1;
        std::fprintf(stdout, "%s\n", ctx.chosen.c_str());
        std::fflush(stdout);
        return 0;
    }

    StartLaunchTarget target = resolve_start_target(argc, argv);
    GtkApplication *app = gtk_application_new("org.spinelos.files", G_APPLICATION_NON_UNIQUE);
    g_signal_connect(app, "activate", G_CALLBACK(+[](GtkApplication *gapp, gpointer d) {
        auto *t = static_cast<StartLaunchTarget *>(d);
        build_files_window(gapp, t->dir, t->select_item);
    }), &target);
    int rc = g_application_run(G_APPLICATION(app), 0, nullptr);
    g_object_unref(app);
    return rc;
}
