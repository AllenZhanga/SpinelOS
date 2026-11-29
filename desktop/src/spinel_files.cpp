#include "common.hpp"
#include "file_associations.hpp"
#include "files_ops.hpp"
#include "files_theme.hpp"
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
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>
#include <utility>

namespace fs = std::filesystem;

namespace {

struct DirItem {
    std::string name;
    fs::path path;
    bool is_dir = false;
    bool is_symlink = false;
    bool is_exec = false;
    std::uintmax_t size = 0;
    std::time_t mtime = 0;
};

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

enum class ClipOp { None, Copy, Cut };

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
    bool loading = true;
    bool updating = false;

    ~DirectoryColumn() {
        g_signal_handlers_disconnect_by_data(selection, this);
        g_clear_object(&selection);
    }
    bool keyboard_focus_pending = false;
};

struct FilesWin {
    GtkApplication *app = nullptr;
    GtkWindow *win = nullptr;
    guint search_timer = 0;

    std::shared_ptr<std::atomic<bool>> alive = std::make_shared<std::atomic<bool>>(true);
    std::shared_ptr<std::atomic<uint64_t>> scan_gen = std::make_shared<std::atomic<uint64_t>>(0);

    GtkWidget *root = nullptr;
    GtkWidget *btn_back = nullptr;
    GtkWidget *btn_fwd = nullptr;
    GtkWidget *btn_up = nullptr;
    GtkWidget *btn_view_mode = nullptr;
    GtkWidget *btn_hidden = nullptr;
    GtkWidget *btn_new_dir = nullptr;
    GtkWidget *btn_path_edit = nullptr;
    GtkWidget *btn_restore_trash = nullptr;
    GtkWidget *btn_empty_trash = nullptr;
    GtkWindow *quick_look_win = nullptr;
    fs::path quick_look_path;

    GtkWidget *crumb_scroll = nullptr;
    GtkWidget *crumb_box = nullptr;
    GtkWidget *path_entry = nullptr;
    GtkWidget *search_entry = nullptr;

    GtkWidget *places_box = nullptr;
    GtkWidget *drives_box = nullptr;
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

    ClipOp clip_op = ClipOp::None;
    std::vector<fs::path> clip_paths;

    std::unordered_map<std::string, GdkTexture *> thumb_cache;
    std::vector<std::string> thumb_lru;
    std::unordered_set<std::string> thumb_inflight;
};

using namespace spinel::files;

struct FileBadge {
    const char *icon_name;
    const char *css_class;
};

FileBadge classify_item(const DirItem &it) {
    if (it.is_dir) return {"folder-symbolic", "sf-ico-dir"};
    std::string ext = to_lower_copy(it.path.extension().string());
    if (ext == ".png" || ext == ".jpg" || ext == ".jpeg" || ext == ".webp" || ext == ".gif" || ext == ".svg") {
        return {"image-x-generic-symbolic", "sf-ico-img"};
    }
    if (ext == ".mp4" || ext == ".mkv" || ext == ".webm" || ext == ".mov" || ext == ".avi") {
        return {"video-x-generic-symbolic", "sf-ico-vid"};
    }
    if (ext == ".mp3" || ext == ".flac" || ext == ".wav" || ext == ".ogg") {
        return {"audio-x-generic-symbolic", "sf-ico-aud"};
    }
    if (ext == ".zip" || ext == ".tar" || ext == ".gz" || ext == ".xz" || ext == ".zst" || ext == ".7z") {
        return {"package-x-generic-symbolic", "sf-ico-arc"};
    }
    if (ext == ".cpp" || ext == ".hpp" || ext == ".c" || ext == ".h" || ext == ".py" ||
        ext == ".js" || ext == ".ts" || ext == ".sh" || ext == ".json" || ext == ".md" ||
        ext == ".txt" || ext == ".conf" || ext == ".css" || ext == ".html") {
        return {"text-x-generic-symbolic", "sf-ico-code"};
    }
    if (it.is_exec || ext == ".appimage") {
        return {"application-x-executable-symbolic", "sf-ico-exec"};
    }
    return {"text-x-generic-symbolic", "sf-ico-file"};
}

// Fast POSIX directory scan (1 fstatat syscall per entry, zero chrono clock conversions)
std::vector<DirItem> scan_dir_posix(const fs::path &dir, std::string *error = nullptr) {
    std::vector<DirItem> out;
    DIR *dp = opendir(dir.c_str());
    if (!dp) {
        if (error) *error = g_strerror(errno);
        return out;
    }
    int dfd = dirfd(dp);
    struct dirent *de = nullptr;
    while ((de = readdir(dp)) != nullptr) {
        const char *name = de->d_name;
        if (name[0] == '.' && (name[1] == '\0' || (name[1] == '.' && name[2] == '\0'))) {
            continue;
        }
        DirItem it;
        it.name = name;
        it.path = dir / name;

        struct stat lst{};
        if (fstatat(dfd, name, &lst, AT_SYMLINK_NOFOLLOW) == 0) {
            it.is_symlink = S_ISLNK(lst.st_mode);
            struct stat st = lst;
            if (it.is_symlink) {
                struct stat target_st{};
                if (fstatat(dfd, name, &target_st, 0) == 0) st = target_st;
            }
            it.is_dir = S_ISDIR(st.st_mode);
            if (!it.is_dir && S_ISREG(st.st_mode)) {
                it.size = static_cast<std::uintmax_t>(st.st_size);
                it.is_exec = (st.st_mode & S_IXUSR) != 0;
            }
            it.mtime = st.st_mtime;
        } else {
            it.is_dir = (de->d_type == DT_DIR);
        }
        out.push_back(std::move(it));
    }
    closedir(dp);

    std::sort(out.begin(), out.end(), [](const DirItem &a, const DirItem &b) {
        if (a.is_dir != b.is_dir) return a.is_dir > b.is_dir;
        return to_lower_copy(a.name) < to_lower_copy(b.name);
    });
    return out;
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
                             bool from_clipboard_cut) {
    if (!fw || sources.empty() || target_dir.empty()) return;
    if (fw->status_label) {
        gtk_label_set_text(GTK_LABEL(fw->status_label),
                           copy_mode ? "正在复制文件..." : "正在移动文件...");
    }
    auto alive = fw->alive;
    launch_async_task("files:xfer", [fw, alive, sources = std::move(sources), target_dir = std::move(target_dir),
                                     copy_mode, from_clipboard_cut]() mutable {
        std::vector<fs::path> results;
        std::string err;
        bool ok = move_or_copy_paths_to_dir(sources, target_dir, copy_mode, results, err);
        struct XferDone {
            FilesWin *fw;
            std::shared_ptr<std::atomic<bool>> alive;
            fs::path target_dir;
            bool ok;
            bool copy_mode;
            bool from_clipboard_cut;
            std::vector<fs::path> results;
            std::string err;
        };
        auto *done = new XferDone{fw, alive, std::move(target_dir), ok, copy_mode, from_clipboard_cut,
                                  std::move(results), std::move(err)};
        g_idle_add(+[](gpointer d) -> gboolean {
            std::unique_ptr<XferDone> msg(static_cast<XferDone *>(d));
            if (!msg->alive->load()) return G_SOURCE_REMOVE;
            if (!msg->ok) {
                show_error_alert(msg->fw, msg->copy_mode ? "复制失败" : "移动失败", msg->err);
                return G_SOURCE_REMOVE;
            }
            if (msg->from_clipboard_cut) {
                msg->fw->clip_op = ClipOp::None;
                msg->fw->clip_paths.clear();
            }
            if (!msg->results.empty() && msg->fw->current_dir == msg->target_dir) {
                msg->fw->pending_select = msg->results.back();
            }
            refresh_current_dir(msg->fw);
            if (msg->fw->status_label) {
                std::string label = msg->results.empty()
                    ? "未变更（源目录与目标目录相同）"
                    : (std::string(msg->copy_mode ? "已复制 " : "已移动 ") +
                       std::to_string(msg->results.size()) + " 项到 " + msg->target_dir.filename().string());
                gtk_label_set_text(GTK_LABEL(msg->fw->status_label), label.c_str());
            }
            return G_SOURCE_REMOVE;
        }, done);
    });
}

void do_paste(FilesWin *fw) {
    if (!fw || fw->clip_op == ClipOp::None || fw->clip_paths.empty()) return;
    bool copy_mode = (fw->clip_op == ClipOp::Copy);
    perform_transfer_to_dir(fw, fw->clip_paths, fw->current_dir, copy_mode, !copy_mode);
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

void open_terminal_at(const fs::path &dir) {
    fs::path target = is_computer_home(dir) ? fs::path(home_dir()) : dir;
    std::string term = has_executable("spinel-terminal") ? "spinel-terminal" : (has_executable("ptyxis") ? "ptyxis" : "foot");
    spawn_argv_detached({term, "--working-directory", target.string()});
}

bool open_store_for_missing_wine(GtkWindow *parent, const GError *launch_error) {
    if (!g_error_matches(launch_error, G_IO_ERROR, G_IO_ERROR_NOT_FOUND) || wine_is_available()) return false;
    g_autoptr(GError) store_error = nullptr;
    if (open_wine_store(parent, &store_error)) return true;
    append_app_log("[Wine] 无法打开应用商店：" + std::string(store_error->message));
    return false;
}

bool run_with_wine(FilesWin *fw, const fs::path &path) {
    g_autoptr(GError) error = nullptr;
    g_autoptr(GSubprocess) process = launch_windows_executable(path, &error);
    if (!process) {
        if (g_error_matches(error, G_IO_ERROR, G_IO_ERROR_NOT_INITIALIZED)) {
            show_windows_runtime_dialog(fw->win, path, true);
            return true;
        }
        if (open_store_for_missing_wine(fw->win, error)) {
            gtk_label_set_text(GTK_LABEL(fw->status_label), "请先准备 Windows 兼容环境，再重新打开此文件。");
            return true;
        }
        show_error_alert(fw, "无法启动 Windows 程序", error->message);
        return false;
    }

    g_autofree char *name = g_filename_display_basename(path.c_str());
    const std::string status = "正在启动 Windows 程序 " + std::string(name) + "。首次运行会初始化虚拟 C 盘。";
    gtk_label_set_text(GTK_LABEL(fw->status_label), status.c_str());

    struct WineExit {
        FilesWin *window;
        std::shared_ptr<std::atomic<bool>> alive;
    };
    g_subprocess_wait_check_async(process, nullptr, +[](GObject *object, GAsyncResult *result, gpointer data) {
        std::unique_ptr<WineExit> ctx(static_cast<WineExit *>(data));
        g_autoptr(GError) wait_error = nullptr;
        if (g_subprocess_wait_check_finish(G_SUBPROCESS(object), result, &wait_error) ||
            !ctx->alive->load()) return;
        if (wait_error->domain == G_SPAWN_EXIT_ERROR) {
            // A Windows program can return a nonzero exit code after a normal cancellation.
            const std::string status = "Windows 程序已退出（代码 " + std::to_string(wait_error->code) + "）。";
            gtk_label_set_text(GTK_LABEL(ctx->window->status_label), status.c_str());
            return;
        }
        show_error_alert(ctx->window, "Windows 程序运行失败",
                         std::string(wait_error->message) + "\n日志位于 " + spinel_state_dir() + "/apps.log");
    }, new WineExit{fw, fw->alive});
    return true;
}

int run_external_wine(const fs::path &path) {
    g_autoptr(GError) error = nullptr;
    g_autoptr(GSubprocess) process = launch_windows_executable(path, &error);
    if (process && g_subprocess_wait_check(process, nullptr, &error)) return 0;
    if (!process && g_error_matches(error, G_IO_ERROR, G_IO_ERROR_NOT_INITIALIZED))
        return run_windows_runtime_dialog(path, true);
    if (!process && open_store_for_missing_wine(nullptr, error)) return 1;

    const bool program_exited = process && g_subprocess_get_if_exited(process);
    const int status = program_exited ? g_subprocess_get_exit_status(process) : 1;
    g_autofree char *name = g_filename_display_basename(path.c_str());
    const std::string title = program_exited ? "Windows 程序已退出" : "无法启动 Windows 程序";
    const std::string detail = std::string(name) + "\n" +
        (program_exited ? "退出代码 " + std::to_string(status) : std::string(error->message)) +
        "\n日志位于 " + spinel_state_dir() + "/apps.log";
    append_app_log("[Wine] " + std::string(error->message));
    g_printerr("%s\n%s\n", title.c_str(), detail.c_str());
    g_autofree char *body = g_markup_escape_text(detail.c_str(), -1);
    std::string output;
    int notification_status = 0;
    run_argv_capture({"notify-send", "--app-name=SpinelOS", "--icon=org.spinelos.WindowsApps",
                      "--", title, body}, output, notification_status);
    return status;
}

bool is_wine_open_app(GAppInfo *app) {
    return app && g_strcmp0(g_app_info_get_id(app), wine_open_desktop_id) == 0;
}

bool is_pkg_install_app(GAppInfo *app) {
    return app && g_strcmp0(g_app_info_get_id(app), pkg_install_desktop_id) == 0;
}

bool launch_file_app(FilesWin *fw, GAppInfo *app, GFile *file) {
    if (is_wine_open_app(app)) {
        g_autofree char *path = g_file_get_path(file);
        if (!path) {
            show_error_alert(fw, "无法启动 Windows 程序", "请先将此文件复制到本地，再打开。");
            return false;
        }
        return run_with_wine(fw, path);
    }
    if (is_pkg_install_app(app)) {
        g_autofree char *path = g_file_get_path(file);
        if (!path) {
            show_error_alert(fw, "无法安装软件包", "请先将此文件复制到本地再安装。");
            return false;
        }
        show_linux_pkg_install_window(fw->app, path);
        return true;
    }
    g_autoptr(GdkAppLaunchContext) context = gdk_display_get_app_launch_context(
        gtk_widget_get_display(GTK_WIDGET(fw->win)));
    if (context) {
        g_app_launch_context_setenv(G_APP_LAUNCH_CONTEXT(context), "XDG_CURRENT_DESKTOP", "SpinelOS:GNOME");
        for (const auto &kv : collect_active_proxy_envs()) {
            g_app_launch_context_setenv(G_APP_LAUNCH_CONTEXT(context), kv.first.c_str(), kv.second.c_str());
        }
    }
    GList files{file, nullptr, nullptr};
    g_autoptr(GError) error = nullptr;
    if (g_app_info_launch(app, &files, G_APP_LAUNCH_CONTEXT(context), &error)) return true;
    show_error_alert(fw, "无法打开文件", error->message);
    return false;
}

struct OpenWithDialog {
    FilesWin *files;
    GFile *file;
    FileOpenType type;
    GtkWindow *window;
    GtkDropDown *apps_dropdown = nullptr;
    GtkCheckButton *set_default = nullptr;
    std::vector<GAppInfo *> apps;

    ~OpenWithDialog() {
        g_object_unref(file);
        for (auto *app : apps) g_object_unref(app);
    }
};

void choose_file_app(FilesWin *fw, GFile *file, const FileOpenType &type, GAppInfo *current_default) {
    auto dialog = std::unique_ptr<OpenWithDialog>(
        new OpenWithDialog{fw, G_FILE(g_object_ref(file)), type, nullptr, nullptr, nullptr, {}});
    auto add_app = [&](GAppInfo *app) {
        if (!app || (is_wine_open_app(app) && !type.windows_exe) ||
            (is_pkg_install_app(app) && !type.linux_pkg) ||
            (!g_app_info_supports_files(app) && !g_app_info_supports_uris(app))) return;
        for (auto *existing : dialog->apps) {
            if (g_app_info_equal(existing, app)) return;
        }
        dialog->apps.push_back(G_APP_INFO(g_object_ref(app)));
    };
    add_app(current_default);
    GList *recommended = g_app_info_get_recommended_for_type(type.content_type.c_str());
    for (auto *entry = recommended; entry; entry = entry->next) {
        auto *app = G_APP_INFO(entry->data);
        if (g_app_info_should_show(app) || is_wine_open_app(app) || is_pkg_install_app(app)) add_app(app);
    }
    g_list_free_full(recommended, g_object_unref);

    GList *all = g_app_info_get_all();
    for (auto *entry = all; entry; entry = entry->next) {
        auto *app = G_APP_INFO(entry->data);
        if (g_app_info_should_show(app)) add_app(app);
    }
    g_list_free_full(all, g_object_unref);
    if (dialog->apps.empty()) {
        show_error_alert(fw, "没有可用的打开方式", "系统里找不到可接收此文件的应用。");
        return;
    }

    auto *window = GTK_WINDOW(gtk_window_new());
    dialog->window = window;
    gtk_window_set_title(window, "打开方式");
    gtk_window_set_transient_for(window, fw->win);
    gtk_window_set_destroy_with_parent(window, TRUE);
    gtk_window_set_modal(window, TRUE);
    gtk_window_set_default_size(window, 420, -1);
    gtk_widget_add_css_class(GTK_WIDGET(window), "sf-win");

    GtkWidget *content = gtk_box_new(GTK_ORIENTATION_VERTICAL, 12);
    gtk_widget_set_margin_start(content, 16);
    gtk_widget_set_margin_end(content, 16);
    gtk_widget_set_margin_top(content, 16);
    gtk_widget_set_margin_bottom(content, 16);
    gtk_window_set_child(window, content);
    g_autofree char *basename = g_file_get_basename(file);
    g_autofree char *file_name = g_filename_display_name(basename);
    GtkWidget *label = gtk_label_new(file_name);
    gtk_label_set_xalign(GTK_LABEL(label), 0.0f);
    gtk_label_set_ellipsize(GTK_LABEL(label), PANGO_ELLIPSIZE_MIDDLE);
    gtk_box_append(GTK_BOX(content), label);

    GtkStringList *names = gtk_string_list_new(nullptr);
    for (auto *app : dialog->apps) {
        std::string name = g_app_info_get_display_name(app);
        if (current_default && g_app_info_equal(app, current_default)) name += "（当前默认）";
        gtk_string_list_append(names, name.c_str());
    }
    dialog->apps_dropdown = GTK_DROP_DOWN(gtk_drop_down_new(G_LIST_MODEL(names), nullptr));
    gtk_drop_down_set_enable_search(dialog->apps_dropdown, TRUE);
    gtk_box_append(GTK_BOX(content), GTK_WIDGET(dialog->apps_dropdown));

    dialog->set_default = GTK_CHECK_BUTTON(gtk_check_button_new_with_label("始终使用所选应用打开这类文件"));
    gtk_widget_set_sensitive(GTK_WIDGET(dialog->set_default), type.can_set_default());
    gtk_box_append(GTK_BOX(content), GTK_WIDGET(dialog->set_default));

    GtkWidget *buttons = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
    gtk_widget_set_halign(buttons, GTK_ALIGN_END);
    GtkWidget *cancel = gtk_button_new_with_label("取消");
    GtkWidget *open = gtk_button_new_with_label("打开");
    gtk_widget_add_css_class(cancel, "sf-tool-btn");
    gtk_widget_add_css_class(open, "sf-tool-btn");
    gtk_widget_add_css_class(open, "is-on");
    gtk_box_append(GTK_BOX(buttons), cancel);
    gtk_box_append(GTK_BOX(buttons), open);
    gtk_box_append(GTK_BOX(content), buttons);

    g_signal_connect_swapped(cancel, "clicked", G_CALLBACK(gtk_window_destroy), window);
    g_signal_connect(open, "clicked", G_CALLBACK(+[](GtkButton *, gpointer data) {
        auto *ctx = static_cast<OpenWithDialog *>(data);
        const auto selected = gtk_drop_down_get_selected(ctx->apps_dropdown);
        if (selected >= ctx->apps.size()) return;
        auto *app = ctx->apps[selected];
        if (gtk_check_button_get_active(ctx->set_default)) {
            g_autoptr(GError) error = nullptr;
            if (!ctx->type.set_default(app, &error)) {
                show_error_alert(ctx->files, "无法保存默认应用", error->message);
                return;
            }
        }
        if (launch_file_app(ctx->files, app, ctx->file)) gtk_window_destroy(ctx->window);
    }), dialog.get());
    g_object_set_data_full(G_OBJECT(window), "open-with-dialog", dialog.release(),
                          +[](gpointer data) { delete static_cast<OpenWithDialog *>(data); });
    gtk_window_set_default_widget(window, open);
    gtk_window_present(window);
}

void open_item_action(FilesWin *fw, const fs::path &path, bool choose_app = false) {
    std::error_code ec;
    if (fs::is_directory(path, ec)) {
        navigate_to(fw, path, true);
        return;
    }

    g_autoptr(GFile) file = g_file_new_for_path(path.c_str());
    g_autoptr(GError) error = nullptr;
    const auto type = query_file_open_type(file, &error);
    if (!type) {
        show_error_alert(fw, "无法打开文件", error->message);
        return;
    }
    if (type->linux_pkg && !choose_app) {
        show_linux_pkg_install_window(fw->app, path);
        return;
    }
    g_autoptr(GAppInfo) app = g_app_info_get_default_for_type(type->content_type.c_str(), false);
    if (is_wine_open_app(app) && !type->windows_exe) g_clear_object(&app);
    if (is_pkg_install_app(app) && !type->linux_pkg) g_clear_object(&app);
    if (choose_app || !app) {
        choose_file_app(fw, file, *type, app);
    } else {
        launch_file_app(fw, app, file);
    }
}

void execute_file_direct(FilesWin *fw, const fs::path &p) {
    std::string dir = p.has_parent_path() ? p.parent_path().string() : home_dir();
    auto envs = collect_active_proxy_envs();
    envs.emplace_back("XDG_CURRENT_DESKTOP", "SpinelOS:GNOME");
    spawn_argv_detached({
        "sh", "-c", "cd \"$1\" && exec \"$2\"", "_", dir, p.string()
    }, envs);
    if (fw && fw->status_label) {
        gtk_label_set_text(GTK_LABEL(fw->status_label), ("已启动执行: " + p.filename().string()).c_str());
    }
}

void execute_file_in_terminal(const fs::path &p, bool force_bash) {
    std::string dir = p.has_parent_path() ? p.parent_path().string() : home_dir();
    std::string term = has_executable("spinel-terminal") ? "spinel-terminal" : (has_executable("ptyxis") ? "ptyxis" : "foot");
    if (force_bash) {
        spawn_argv_detached({
            term, "--working-directory", dir, "-e",
            "sh", "-c", "bash \"$1\"; echo \"\"; echo \"[执行结束，按回车关闭]\"; read _", "_", p.string()
        });
    } else {
        spawn_argv_detached({
            term, "--working-directory", dir, "-e",
            "sh", "-c", "\"$1\"; echo \"\"; echo \"[执行结束，按回车关闭]\"; read _", "_", p.string()
        });
    }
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

std::string extract_asar_png_icon(const fs::path &asar_path, const std::string &slug) {
    std::ifstream ifs(asar_path, std::ios::binary | std::ios::ate);
    if (!ifs.is_open()) return "";
    std::streamsize total_sz = ifs.tellg();
    if (total_sz < 32) return "";
    ifs.seekg(0, std::ios::beg);

    uint8_t hdr[16]{};
    if (!ifs.read(reinterpret_cast<char *>(hdr), 16)) return "";
    auto u32le = [](const uint8_t *p) -> uint32_t {
        return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) |
               (static_cast<uint32_t>(p[2]) << 16) | (static_cast<uint32_t>(p[3]) << 24);
    };
    uint32_t pickle_sz = u32le(hdr + 4);
    uint32_t jlen = u32le(hdr + 12);
    if (jlen == 0 || jlen > 4u * 1024u * 1024u || 8ULL + pickle_sz > static_cast<uint64_t>(total_sz)) {
        return "";
    }

    std::string jstr(jlen, '\0');
    if (!ifs.read(&jstr[0], jlen)) return "";
    uint64_t base_offset = 8ULL + pickle_sz;

    for (const char *key : {"\"icon.png\":{", "\"code.png\":{", "\"logo.png\":{", "\"app.png\":{"}) {
        size_t pos = jstr.find(key);
        if (pos == std::string::npos) continue;
        size_t obj_start = jstr.find('{', pos);
        size_t obj_end = jstr.find('}', obj_start);
        if (obj_start == std::string::npos || obj_end == std::string::npos) continue;
        std::string sub = jstr.substr(obj_start, obj_end - obj_start + 1);

        auto find_uint = [&](const char *field, uint64_t &out_val) -> bool {
            size_t fp = sub.find(field);
            if (fp == std::string::npos) return false;
            fp = sub.find(':', fp);
            if (fp == std::string::npos) return false;
            ++fp;
            while (fp < sub.size() && (sub[fp] == ' ' || sub[fp] == '"')) ++fp;
            if (fp >= sub.size() || !std::isdigit(static_cast<unsigned char>(sub[fp]))) return false;
            out_val = std::strtoull(sub.c_str() + fp, nullptr, 10);
            return true;
        };

        uint64_t sz = 0, off = 0;
        if (!find_uint("\"size\"", sz) || !find_uint("\"offset\"", off)) continue;
        if (sz < 16 || sz > 4ULL * 1024 * 1024 || base_offset + off + sz > static_cast<uint64_t>(total_sz)) continue;

        std::string bytes(sz, '\0');
        ifs.seekg(static_cast<std::streamoff>(base_offset + off), std::ios::beg);
        if (!ifs.read(&bytes[0], static_cast<std::streamsize>(sz))) continue;
        static const uint8_t kPngMagic[8] = {0x89, 'P', 'N', 'G', '\r', '\n', 0x1a, '\n'};
        if (std::memcmp(bytes.data(), kPngMagic, 8) != 0) continue;

        std::error_code ec;
        fs::path icon_dir = fs::path(home_dir()) / ".local/share/icons/hicolor/256x256/apps";
        fs::create_directories(icon_dir, ec);
        fs::path out_png = icon_dir / ("spinelos-user-" + slug + ".png");
        std::ofstream ofs(out_png, std::ios::binary);
        if (ofs.is_open()) {
            ofs.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
            return out_png.string();
        }
    }
    return "";
}

std::string find_nearby_app_icon(const fs::path &exe_path, const std::string &slug) {
    std::error_code ec;
    fs::path dir = exe_path.parent_path();
    std::string stem_low = to_lower_copy(exe_path.stem().string());
    const std::vector<fs::path> probe_dirs = {dir, dir / "resources", dir / "icons"};
    std::string fallback;
    for (const auto &d : probe_dirs) {
        if (!fs::is_directory(d, ec)) continue;
        for (const auto &ent : fs::directory_iterator(d, ec)) {
            if (!ent.is_regular_file(ec)) continue;
            std::string fn = ent.path().filename().string();
            std::string fn_low = to_lower_copy(fn);
            std::string ext = to_lower_copy(ent.path().extension().string());
            if (fn == ".DirIcon" || ext == ".png" || ext == ".svg") {
                if (!stem_low.empty() && fn_low.find(stem_low) != std::string::npos) {
                    return ent.path().string();
                }
                if (fn == ".DirIcon" || fn_low == "icon.png" || fn_low == "icon.svg") {
                    return ent.path().string();
                }
                if (fallback.empty()) fallback = ent.path().string();
            }
        }
    }
    if (!fallback.empty()) return fallback;
    fs::path asar = dir / "resources/app.asar";
    if (fs::is_regular_file(asar, ec)) {
        std::string extracted = extract_asar_png_icon(asar, slug);
        if (!extracted.empty()) return extracted;
    }
    return "application-x-executable";
}

fs::path user_desktop_entry_path(const fs::path &exe_path) {
    return fs::path(home_dir()) / ".local/share/applications" /
           ("spinelos-user-" + sanitize_app_slug(exe_path.filename().string()) + ".desktop");
}

void notify_shell_apps_changed() {
    GError *err = nullptr;
    GDBusConnection *bus = g_bus_get_sync(G_BUS_TYPE_SESSION, nullptr, &err);
    if (err) g_error_free(err);
    if (bus) {
        g_dbus_connection_call(
            bus, "org.spinelos.shell", "/org/spinelos/shell", "org.gtk.Actions",
            "Activate",
            g_variant_new("(sava{sv})", "sync-desktop", nullptr, nullptr),
            nullptr, G_DBUS_CALL_FLAGS_NONE, 1000, nullptr, nullptr, nullptr);
        g_object_unref(bus);
    }
}

void do_remove_from_app_center(FilesWin *fw, const fs::path &target) {
    std::error_code ec;
    fs::path desk = user_desktop_entry_path(target);
    fs::remove(desk, ec);
    fs::path apps_dir = fs::path(home_dir()) / ".local/share/applications";
    if (has_executable("update-desktop-database")) {
        std::string out;
        int rc = 1;
        run_argv_capture({"update-desktop-database", apps_dir.string()}, out, rc);
    }
    notify_shell_apps_changed();
    if (fw->status_label) {
        gtk_label_set_text(GTK_LABEL(fw->status_label),
                           ("已从应用中心移除: " + target.filename().string()).c_str());
    }
}

void do_add_to_app_center(FilesWin *fw, const fs::path &target) {
    GtkWindow *dlg = GTK_WINDOW(gtk_window_new());
    gtk_window_set_title(dlg, "添加到应用中心与启动器");
    gtk_window_set_transient_for(dlg, fw->win);
    gtk_window_set_modal(dlg, TRUE);
    gtk_window_set_default_size(dlg, 430, -1);
    gtk_widget_add_css_class(GTK_WIDGET(dlg), "sf-win");

    GtkWidget *box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 10);
    gtk_widget_set_margin_top(box, 16);
    gtk_widget_set_margin_bottom(box, 16);
    gtk_widget_set_margin_start(box, 16);
    gtk_widget_set_margin_end(box, 16);

    GtkWidget *name_lbl = gtk_label_new("应用名称");
    gtk_widget_set_halign(name_lbl, GTK_ALIGN_START);
    GtkWidget *name_entry = gtk_entry_new();
    gtk_widget_add_css_class(name_entry, "sf-entry");
    gtk_editable_set_text(GTK_EDITABLE(name_entry), guess_friendly_app_name(target).c_str());

    GtkWidget *scheme_lbl = gtk_label_new("URL 协议（选填，例如 antigravity，用于浏览器登录回调）");
    gtk_widget_set_halign(scheme_lbl, GTK_ALIGN_START);
    gtk_widget_add_css_class(scheme_lbl, "sf-muted");
    GtkWidget *scheme_entry = gtk_entry_new();
    gtk_widget_add_css_class(scheme_entry, "sf-entry");
    gtk_entry_set_placeholder_text(GTK_ENTRY(scheme_entry), "留空则只创建普通应用快捷方式");

    GtkWidget *term_chk = gtk_check_button_new_with_label("在终端中运行（CLI 脚本或命令行程序勾选）");
    std::string ext_low = to_lower_copy(target.extension().string());
    if (ext_low == ".sh") gtk_check_button_set_active(GTK_CHECK_BUTTON(term_chk), TRUE);

    GtkWidget *btns = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
    gtk_widget_set_halign(btns, GTK_ALIGN_END);
    GtkWidget *cancel_btn = gtk_button_new_with_label("取消");
    gtk_widget_add_css_class(cancel_btn, "sf-tool-btn");
    GtkWidget *ok_btn = gtk_button_new_with_label("添加到应用中心");
    gtk_widget_add_css_class(ok_btn, "sf-tool-btn");
    gtk_widget_add_css_class(ok_btn, "is-on");
    gtk_box_append(GTK_BOX(btns), cancel_btn);
    gtk_box_append(GTK_BOX(btns), ok_btn);

    gtk_box_append(GTK_BOX(box), name_lbl);
    gtk_box_append(GTK_BOX(box), name_entry);
    gtk_box_append(GTK_BOX(box), scheme_lbl);
    gtk_box_append(GTK_BOX(box), scheme_entry);
    gtk_box_append(GTK_BOX(box), term_chk);
    gtk_box_append(GTK_BOX(box), btns);
    gtk_window_set_child(dlg, box);

    struct AddAppCtx {
        FilesWin *fw;
        GtkWindow *dlg;
        GtkWidget *name_entry;
        GtkWidget *scheme_entry;
        GtkWidget *term_chk;
        fs::path target;
    };
    auto *ctx = new AddAppCtx{fw, dlg, name_entry, scheme_entry, term_chk, target};

    g_signal_connect(cancel_btn, "clicked", G_CALLBACK(+[](GtkButton *, gpointer d) {
        gtk_window_close(static_cast<AddAppCtx *>(d)->dlg);
    }), ctx);

    auto submit_cb = +[](GtkWidget *, gpointer d) {
        auto *c = static_cast<AddAppCtx *>(d);
        std::string app_name = trim_copy(gtk_editable_get_text(GTK_EDITABLE(c->name_entry)));
        if (app_name.empty()) app_name = guess_friendly_app_name(c->target);
        for (char &ch : app_name) {
            if (ch == '\n' || ch == '\r') ch = ' ';
        }
        std::string scheme = sanitize_url_scheme(gtk_editable_get_text(GTK_EDITABLE(c->scheme_entry)));
        bool in_term = gtk_check_button_get_active(GTK_CHECK_BUTTON(c->term_chk)) == TRUE;

        std::error_code ec;
        auto st = fs::symlink_status(c->target, ec);
        if (!ec) {
            fs::permissions(c->target, st.permissions() | fs::perms::owner_exec | fs::perms::group_exec, ec);
        }

        fs::path apps_dir = fs::path(home_dir()) / ".local/share/applications";
        fs::create_directories(apps_dir, ec);
        fs::path desk_path = user_desktop_entry_path(c->target);
        std::string desk_id = desk_path.filename().string();

        std::string exe_str = c->target.string();
        std::string quoted_exe;
        quoted_exe.reserve(exe_str.size() + 4);
        quoted_exe += '"';
        for (char ch : exe_str) {
            if (ch == '"' || ch == '\\') quoted_exe += '\\';
            quoted_exe += ch;
        }
        quoted_exe += '"';

        std::string slug = sanitize_app_slug(c->target.filename().string());
        std::string icon = find_nearby_app_icon(c->target, slug);
        std::ostringstream oss;
        oss << "[Desktop Entry]\n"
            << "Name=" << app_name << "\n"
            << "Exec=" << quoted_exe << " %U\n"
            << "Path=" << c->target.parent_path().string() << "\n"
            << "Icon=" << icon << "\n"
            << "Terminal=" << (in_term ? "true" : "false") << "\n"
            << "Type=Application\n"
            << "Categories=Utility;Application;\n"
            << "StartupWMClass=" << app_name << "\n";
        if (!scheme.empty()) {
            oss << "MimeType=x-scheme-handler/" << scheme << ";\n";
        }

        std::ofstream ofs(desk_path);
        bool ok = ofs.is_open();
        if (ok) {
            ofs << oss.str();
            ofs.close();
        }
        FilesWin *win = c->fw;
        gtk_window_close(c->dlg);

        if (!ok) {
            show_error_alert(win, "注册快捷方式失败", "无法写入 " + desk_path.string());
            return;
        }

        if (has_executable("update-desktop-database")) {
            std::string out;
            int rc = 1;
            run_argv_capture({"update-desktop-database", apps_dir.string()}, out, rc);
        }
        if (!scheme.empty() && has_executable("xdg-mime")) {
            std::string out;
            int rc = 1;
            run_argv_capture({"xdg-mime", "default", desk_id, "x-scheme-handler/" + scheme}, out, rc);
        }
        notify_shell_apps_changed();
        if (win && win->status_label) {
            std::string msg = "已添加到应用中心与 Alt+Space 启动器: " + app_name;
            if (!scheme.empty()) msg += "（已绑定 " + scheme + "://）";
            gtk_label_set_text(GTK_LABEL(win->status_label), msg.c_str());
        }
    };

    g_signal_connect(ok_btn, "clicked", G_CALLBACK(submit_cb), ctx);
    g_signal_connect(name_entry, "activate", G_CALLBACK(submit_cb), ctx);
    g_signal_connect(scheme_entry, "activate", G_CALLBACK(submit_cb), ctx);
    g_signal_connect(dlg, "destroy", G_CALLBACK(+[](GtkWidget *, gpointer d) {
        delete static_cast<AddAppCtx *>(d);
    }), ctx);

    gtk_window_present(dlg);
    gtk_widget_grab_focus(name_entry);
}

void refresh_current_dir(FilesWin *fw);

void run_archive_task(FilesWin *fw,
                      const std::string &status_msg,
                      const std::vector<std::string> &argv,
                      const fs::path &select_after) {
    if (fw->status_label) gtk_label_set_text(GTK_LABEL(fw->status_label), status_msg.c_str());
    auto alive = fw->alive;
    struct ArchiveDoneIdle {
        FilesWin *fw;
        std::shared_ptr<std::atomic<bool>> alive;
        int rc;
        std::string out;
        fs::path select_after;
    };
    std::thread([fw, alive, argv, select_after]() {
        std::string out;
        int rc = 1;
        run_argv_capture(argv, out, rc);
        g_idle_add(+[](gpointer d) -> gboolean {
            std::unique_ptr<ArchiveDoneIdle> msg(static_cast<ArchiveDoneIdle *>(d));
            if (!msg->alive->load()) return G_SOURCE_REMOVE;
            if (msg->rc == 0) {
                msg->fw->pending_select = msg->select_after;
                refresh_current_dir(msg->fw);
            } else {
                if (msg->fw->status_label) gtk_label_set_text(GTK_LABEL(msg->fw->status_label), "归档操作失败");
                show_error_alert(msg->fw, "压缩 / 解压失败",
                                 msg->out.empty() ? "请检查文件权限或格式是否完整。" : msg->out);
            }
            return G_SOURCE_REMOVE;
        }, new ArchiveDoneIdle{fw, alive, rc, std::move(out), select_after});
    }).detach();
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
    std::vector<std::string> argv = {"bsdtar", "-a", "-cf", out_zip.string(), "-C", parent.string()};
    for (const auto &t : targets) {
        argv.push_back(t.filename().string());
    }
    run_archive_task(fw, "正在压缩: " + out_zip.filename().string() + " ...", argv, out_zip);
}

void show_properties(FilesWin *fw, const fs::path &p) {
    std::error_code ec;
    auto st = fs::symlink_status(p, ec);
    std::ostringstream oss;
    oss << "完整路径: " << p.string() << "\n"
        << "类型: " << (fs::is_directory(p, ec) ? "文件夹" : "文件") << "\n";
    if (!fs::is_directory(p, ec)) {
        auto sz = fs::file_size(p, ec);
        oss << "大小: " << format_size(ec ? 0 : sz) << " (" << (ec ? 0 : sz) << " 字节)\n";
    }
    oss << "权限: " << format_perms(st.permissions());
    show_error_alert(fw, "属性 · " + p.filename().string(), oss.str());
}

void close_quick_look(FilesWin *fw) {
    if (!fw || !fw->quick_look_win) return;
    GtkWindow *ql = fw->quick_look_win;
    fw->quick_look_win = nullptr;
    fw->quick_look_path.clear();
    gtk_window_destroy(ql);
}

void open_quick_look(FilesWin *fw, const fs::path &p) {
    if (!fw || p.empty()) return;
    if (fw->quick_look_win) {
        bool same = (fw->quick_look_path == p);
        close_quick_look(fw);
        if (same) return;
    }

    std::error_code ec;
    bool is_dir = fs::is_directory(p, ec);
    auto sz = is_dir ? 0ULL : fs::file_size(p, ec);
    if (ec) sz = 0;

    GtkWidget *ql_w = gtk_window_new();
    GtkWindow *ql = GTK_WINDOW(ql_w);
    fw->quick_look_win = ql;
    fw->quick_look_path = p;
    gtk_window_set_transient_for(ql, fw->win);
    gtk_window_set_destroy_with_parent(ql, TRUE);
    gtk_window_set_default_size(ql, 720, 520);
    gtk_window_set_title(ql, ("快速预览 · " + p.filename().string()).c_str());
    gtk_widget_add_css_class(ql_w, "sf-win");

    GtkWidget *vbox = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
    GtkWidget *hdr = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 10);
    gtk_widget_add_css_class(hdr, "sf-ql-header");

    GtkWidget *title_box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 2);
    gtk_widget_set_hexpand(title_box, TRUE);
    GtkWidget *lbl_name = gtk_label_new(p.filename().string().c_str());
    gtk_widget_add_css_class(lbl_name, "sf-ql-title");
    gtk_widget_set_halign(lbl_name, GTK_ALIGN_START);
    gtk_label_set_ellipsize(GTK_LABEL(lbl_name), PANGO_ELLIPSIZE_MIDDLE);

    std::ostringstream sub_oss;
    if (is_dir) {
        size_t child_cnt = 0;
        for (const auto &e : fs::directory_iterator(p, fs::directory_options::skip_permission_denied, ec)) {
            (void)e;
            ++child_cnt;
            if (child_cnt >= 5000) break;
        }
        sub_oss << "文件夹 · " << (child_cnt >= 5000 ? "5000+" : std::to_string(child_cnt)) << " 个直接项目";
    } else {
        sub_oss << format_size(sz) << " · " << p.parent_path().string();
    }
    GtkWidget *lbl_sub = gtk_label_new(sub_oss.str().c_str());
    gtk_widget_add_css_class(lbl_sub, "sf-muted");
    gtk_widget_set_halign(lbl_sub, GTK_ALIGN_START);
    gtk_label_set_ellipsize(GTK_LABEL(lbl_sub), PANGO_ELLIPSIZE_MIDDLE);
    gtk_box_append(GTK_BOX(title_box), lbl_name);
    gtk_box_append(GTK_BOX(title_box), lbl_sub);
    gtk_box_append(GTK_BOX(hdr), title_box);

    auto *open_path = new fs::path(p);
    g_object_set_data_full(G_OBJECT(ql_w), "sf-ql-path", open_path, +[](gpointer x) { delete static_cast<fs::path *>(x); });

    GtkWidget *btn_open = gtk_button_new_with_label(is_dir ? "在此进入" : "用默认程序打开");
    gtk_widget_add_css_class(btn_open, "sf-tool-btn");
    g_signal_connect(btn_open, "clicked", G_CALLBACK(+[](GtkButton *, gpointer d) {
        auto *w = static_cast<FilesWin *>(d);
        fs::path target = w->quick_look_path;
        close_quick_look(w);
        open_item_action(w, target);
    }), fw);
    gtk_box_append(GTK_BOX(hdr), btn_open);

    if (is_dir) {
        GtkWidget *btn_term = gtk_button_new_with_label("终端");
        gtk_widget_add_css_class(btn_term, "sf-tool-btn");
        g_signal_connect(btn_term, "clicked", G_CALLBACK(+[](GtkButton *, gpointer d) {
            auto *w = static_cast<FilesWin *>(d);
            open_terminal_at(w->quick_look_path);
        }), fw);
        gtk_box_append(GTK_BOX(hdr), btn_term);
    }

    GtkWidget *btn_copy = gtk_button_new_with_label("复制路径");
    gtk_widget_add_css_class(btn_copy, "sf-tool-btn");
    g_signal_connect(btn_copy, "clicked", G_CALLBACK(+[](GtkButton *, gpointer d) {
        auto *w = static_cast<FilesWin *>(d);
        if (GdkDisplay *disp = gdk_display_get_default()) {
            gdk_clipboard_set_text(gdk_display_get_clipboard(disp), w->quick_look_path.string().c_str());
        }
        if (w->status_label) {
            gtk_label_set_text(GTK_LABEL(w->status_label), ("已复制路径: " + w->quick_look_path.string()).c_str());
        }
    }), fw);
    gtk_box_append(GTK_BOX(hdr), btn_copy);

    GtkWidget *btn_close = gtk_button_new_from_icon_name("window-close-symbolic");
    gtk_widget_add_css_class(btn_close, "sf-tool-btn");
    g_signal_connect(btn_close, "clicked", G_CALLBACK(+[](GtkButton *, gpointer d) {
        close_quick_look(static_cast<FilesWin *>(d));
    }), fw);
    gtk_box_append(GTK_BOX(hdr), btn_close);

    gtk_box_append(GTK_BOX(vbox), hdr);

    GtkWidget *body = gtk_box_new(GTK_ORIENTATION_VERTICAL, 10);
    gtk_widget_add_css_class(body, "sf-ql-body");
    gtk_widget_set_vexpand(body, TRUE);

    if (!is_dir && is_image_file(p)) {
        GtkWidget *frame = gtk_box_new(GTK_ORIENTATION_VERTICAL, 8);
        gtk_widget_add_css_class(frame, "sf-ql-frame");
        gtk_widget_set_vexpand(frame, TRUE);
        g_autoptr(GFile) gf = g_file_new_for_path(p.c_str());
        GtkWidget *pic = gtk_picture_new_for_file(gf);
        gtk_picture_set_can_shrink(GTK_PICTURE(pic), TRUE);
        gtk_picture_set_content_fit(GTK_PICTURE(pic), GTK_CONTENT_FIT_CONTAIN);
        gtk_widget_set_vexpand(pic, TRUE);
        gtk_widget_set_hexpand(pic, TRUE);
        gtk_box_append(GTK_BOX(frame), pic);

        int img_w = 0, img_h = 0;
        if (gdk_pixbuf_get_file_info(p.c_str(), &img_w, &img_h)) {
            std::string dim = std::to_string(img_w) + " × " + std::to_string(img_h) + " px";
            gtk_label_set_text(GTK_LABEL(lbl_sub), (sub_oss.str() + " · " + dim).c_str());
        }
        gtk_box_append(GTK_BOX(body), frame);
    } else if (!is_dir && is_archive_file(p)) {
        GtkWidget *scroll = gtk_scrolled_window_new();
        gtk_widget_add_css_class(scroll, "sf-ql-frame");
        gtk_widget_set_vexpand(scroll, TRUE);
        GtkWidget *tv = gtk_text_view_new();
        gtk_widget_add_css_class(tv, "sf-ql-code");
        gtk_text_view_set_editable(GTK_TEXT_VIEW(tv), FALSE);
        gtk_text_view_set_cursor_visible(GTK_TEXT_VIEW(tv), FALSE);
        gtk_text_view_set_wrap_mode(GTK_TEXT_VIEW(tv), GTK_WRAP_WORD_CHAR);
        gtk_text_buffer_set_text(gtk_text_view_get_buffer(GTK_TEXT_VIEW(tv)), "正在读取压缩包目录...", -1);
        gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(scroll), tv);
        gtk_box_append(GTK_BOX(body), scroll);

        g_object_ref(tv);
        auto alive = fw->alive;
        launch_async_task("files:ql-arc", [fw, alive, p, tv]() {
            std::string out;
            int rc = 1;
            run_argv_capture({"bsdtar", "-tf", p.string()}, out, rc);
            auto lines = split_lines(out);
            std::ostringstream preview;
            if (rc != 0 && lines.empty()) {
                preview << "无法列出压缩包内容。";
            } else {
                const size_t limit = 250;
                for (size_t i = 0; i < lines.size() && i < limit; ++i) {
                    preview << lines[i] << "\n";
                }
                if (lines.size() > limit) {
                    preview << "\n... 共 " << lines.size() << " 项（仅展示前 " << limit << " 项）\n";
                }
            }
            struct ArcMsg {
                FilesWin *fw;
                std::shared_ptr<std::atomic<bool>> alive;
                GtkWidget *tv;
                std::string text;
            };
            auto *msg = new ArcMsg{fw, alive, tv, preview.str()};
            g_idle_add(+[](gpointer d) -> gboolean {
                std::unique_ptr<ArcMsg> m(static_cast<ArcMsg *>(d));
                if (m->alive->load() && m->fw->quick_look_win && gtk_widget_get_parent(m->tv)) {
                    gtk_text_buffer_set_text(gtk_text_view_get_buffer(GTK_TEXT_VIEW(m->tv)), m->text.c_str(), -1);
                }
                g_object_unref(m->tv);
                return G_SOURCE_REMOVE;
            }, msg);
        });
    } else {
        bool show_text = !is_dir && (is_text_previewable_file(p) || sz <= 256 * 1024);
        bool truncated = false, is_binary = false;
        std::string txt = show_text ? read_text_preview(p, 65536, truncated, is_binary) : "";
        if (show_text && !is_binary) {
            if (truncated) txt += "\n\n...（文件较大，仅展示前 64 KB）";
            if (txt.empty()) txt = "(空文件)";
            GtkWidget *scroll = gtk_scrolled_window_new();
            gtk_widget_add_css_class(scroll, "sf-ql-frame");
            gtk_widget_set_vexpand(scroll, TRUE);
            GtkWidget *tv = gtk_text_view_new();
            gtk_widget_add_css_class(tv, "sf-ql-code");
            gtk_text_view_set_editable(GTK_TEXT_VIEW(tv), FALSE);
            gtk_text_view_set_cursor_visible(GTK_TEXT_VIEW(tv), FALSE);
            gtk_text_view_set_wrap_mode(GTK_TEXT_VIEW(tv), GTK_WRAP_WORD_CHAR);
            gtk_text_buffer_set_text(gtk_text_view_get_buffer(GTK_TEXT_VIEW(tv)), txt.c_str(), -1);
            gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(scroll), tv);
            gtk_box_append(GTK_BOX(body), scroll);
        } else {
            GtkWidget *card = gtk_box_new(GTK_ORIENTATION_VERTICAL, 8);
            gtk_widget_add_css_class(card, "sf-ql-frame");
            gtk_widget_set_vexpand(card, TRUE);
            gtk_widget_set_valign(card, GTK_ALIGN_CENTER);
            DirItem dummy;
            dummy.name = p.filename().string();
            dummy.path = p;
            dummy.is_dir = is_dir;
            dummy.size = sz;
            FileBadge badge = classify_item(dummy);
            GtkWidget *ico = gtk_image_new_from_icon_name(badge.icon_name);
            gtk_image_set_pixel_size(GTK_IMAGE(ico), 72);
            gtk_widget_add_css_class(ico, badge.css_class);

            auto st = fs::symlink_status(p, ec);
            g_autofree char *ctype = is_dir ? g_strdup("inode/directory")
                                           : g_content_type_guess(p.filename().c_str(), nullptr, 0, nullptr);
            std::ostringstream meta;
            meta << "类型: " << (ctype ? ctype : "application/octet-stream") << "\n"
                 << "权限: " << format_perms(st.permissions()) << "\n"
                 << "路径: " << p.string();
            GtkWidget *lbl_meta = gtk_label_new(meta.str().c_str());
            gtk_label_set_justify(GTK_LABEL(lbl_meta), GTK_JUSTIFY_CENTER);
            gtk_label_set_selectable(GTK_LABEL(lbl_meta), TRUE);
            gtk_box_append(GTK_BOX(card), ico);
            gtk_box_append(GTK_BOX(card), lbl_meta);
            gtk_box_append(GTK_BOX(body), card);
        }
    }

    gtk_box_append(GTK_BOX(vbox), body);
    gtk_window_set_child(ql, vbox);

    GtkEventController *ql_key = gtk_event_controller_key_new();
    g_signal_connect(ql_key, "key-pressed", G_CALLBACK(+[](GtkEventControllerKey *, guint keyval, guint, GdkModifierType, gpointer d) -> gboolean {
        if (keyval == GDK_KEY_Escape || keyval == GDK_KEY_space) {
            close_quick_look(static_cast<FilesWin *>(d));
            return TRUE;
        }
        return FALSE;
    }), fw);
    gtk_widget_add_controller(ql_w, ql_key);

    g_signal_connect(ql_w, "destroy", G_CALLBACK(+[](GtkWidget *, gpointer d) {
        auto *w = static_cast<FilesWin *>(d);
        w->quick_look_win = nullptr;
        w->quick_look_path.clear();
    }), fw);
    gtk_window_present(ql);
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
        add_btn(("压缩这 " + n_str + " 项为 .zip").c_str(), false, [fw, sel]() { do_compress_zip(fw, sel); });
        add_btn(("复制选中的 " + n_str + " 项 (Ctrl+C)").c_str(), false, [fw, sel]() {
            fw->clip_op = ClipOp::Copy;
            fw->clip_paths = sel;
        });
        add_btn(("剪切选中的 " + n_str + " 项 (Ctrl+X)").c_str(), false, [fw, sel]() {
            fw->clip_op = ClipOp::Cut;
            fw->clip_paths = sel;
        });
        add_btn(("移至回收站 " + n_str + " 项 (Delete)").c_str(), true, [fw]() { do_delete_selected(fw, false); });
    } else if (!item_path.empty()) {
        fw->selected_path = item_path;
        std::error_code ec;
        bool is_dir = fs::is_directory(item_path, ec);
        bool is_windows_exe = is_windows_executable(item_path);
        LinuxPackageKind pkg_kind = detect_linux_package_kind(item_path);
        bool is_exec_file = !is_dir && !is_windows_exe && (::access(item_path.c_str(), X_OK) == 0);
        if (is_windows_exe) {
            add_btn("运行 Windows 程序", false, [fw, item_path]() { run_with_wine(fw, item_path); });
            add_btn("兼容设置…", false, [fw, item_path]() { show_windows_runtime_dialog(fw->win, item_path); });
        } else if (pkg_kind != LinuxPackageKind::None) {
            const char *lbl = (pkg_kind == LinuxPackageKind::Deb) ? "安装到兼容容器 (.deb)" : "安装到兼容容器 (.rpm)";
            add_btn(lbl, false, [fw, item_path]() { show_linux_pkg_install_window(fw->app, item_path); });
            add_btn("管理已安装 .deb / .rpm 应用…", false, [fw]() { show_linux_pkgs_window(fw->app); });
        } else if (is_exec_file) {
            add_btn("执行", false, [fw, item_path]() { execute_file_direct(fw, item_path); });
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
                    [fw, item_path]() { do_add_to_app_center(fw, item_path); });
            if (registered) {
                add_btn("从应用中心移除", true, [fw, item_path]() { do_remove_from_app_center(fw, item_path); });
            }
        }
        add_btn("打开", false, [fw, item_path]() { open_item_action(fw, item_path); });
        add_btn("快速预览 (Space)", false, [fw, item_path]() { open_quick_look(fw, item_path); });
        if (!is_dir) add_btn("打开方式…", false, [fw, item_path]() { open_item_action(fw, item_path, true); });
        if (is_dir) {
            add_btn("在此目录打开终端", false, [item_path]() { open_terminal_at(item_path); });
            add_btn("在平行沙箱中打开工作区", false, [fw, item_path]() {
                if (fw && fw->status_label) {
                    gtk_label_set_text(GTK_LABEL(fw->status_label), "正在拉起平行沙箱桌面...");
                }
                std::thread([item_path]() {
                    std::string err;
                    if (launch_in_sandbox({"spinel-terminal"}, item_path.string(), err)) {
                        if (has_executable("gdbus")) {
                            std::string out;
                            int rc = 1;
                            run_argv_capture({
                                "gdbus", "call", "--session",
                                "--dest", "org.spinelos.shell",
                                "--object-path", "/org/spinelos/shell",
                                "--method", "org.gtk.Actions.Activate",
                                "sync-sandbox", "['show']", "{}"
                            }, out, rc);
                        }
                    } else {
                        append_app_log("[Files Sandbox] failed: " + err);
                    }
                }).detach();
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
        add_btn("压缩为 .zip", false, [fw, item_path]() { do_compress_zip(fw, {item_path}); });
        add_btn("复制 (Ctrl+C)", false, [fw, item_path]() {
            fw->clip_op = ClipOp::Copy;
            fw->clip_paths = {item_path};
        });
        add_btn("剪切 (Ctrl+X)", false, [fw, item_path]() {
            fw->clip_op = ClipOp::Cut;
            fw->clip_paths = {item_path};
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
        if (fw->clip_op != ClipOp::None && !fw->clip_paths.empty()) {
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
        perform_transfer_to_dir(win, std::move(sources), std::move(dest), copy_mode, false);
        return TRUE;
    }), fw);
    gtk_widget_add_controller(target_widget, GTK_EVENT_CONTROLLER(drop));
}

void rebuild_sidebar(FilesWin *fw) {
    clear_box_children(fw->places_box);
    clear_box_children(fw->drives_box);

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
}

void refresh_current_dir(FilesWin *fw) {
    update_directory_location(fw);
    bool in_home = is_computer_home(fw->current_dir);
    gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(fw->content_scroll),
                                   GTK_POLICY_AUTOMATIC, GTK_POLICY_AUTOMATIC);
    if (in_home) {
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
        refresh_columns(fw);
        return;
    }

    fw->scanning = true;
    update_status_bar(fw);

    uint64_t gen = ++(*fw->scan_gen);
    fs::path dir = fw->current_dir;
    auto alive = fw->alive;
    auto gen_ptr = fw->scan_gen;

    struct ScanResultIdle {
        FilesWin *fw;
        std::shared_ptr<std::atomic<bool>> alive;
        std::shared_ptr<std::atomic<uint64_t>> gen_ptr;
        uint64_t gen;
        std::vector<DirItem> items;
    };

    std::thread([fw, alive, gen_ptr, gen, dir]() {
        auto scanned = scan_dir_posix(dir);
        if (!alive->load() || gen_ptr->load() != gen) return;
        auto *res = new ScanResultIdle{fw, alive, gen_ptr, gen, std::move(scanned)};
        g_idle_add(+[](gpointer d) -> gboolean {
            std::unique_ptr<ScanResultIdle> msg(static_cast<ScanResultIdle *>(d));
            if (!msg->alive->load() || msg->gen_ptr->load() != msg->gen) return G_SOURCE_REMOVE;
            msg->fw->scanning = false;
            msg->fw->items = std::move(msg->items);
            apply_visible_filter(msg->fw);
            return G_SOURCE_REMOVE;
        }, res);
    }).detach();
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
    struct Result {
        std::shared_ptr<DirectoryColumn> column;
        std::shared_ptr<std::atomic<bool>> alive;
        uint64_t generation;
        std::vector<DirItem> items;
        std::string error;
    };
    std::thread([column, alive, generation, path]() {
        std::string error;
        auto items = scan_dir_posix(path, &error);
        auto *result = new Result{column, alive, generation, std::move(items), std::move(error)};
        g_idle_add(+[](gpointer data) -> gboolean {
            std::unique_ptr<Result> result(static_cast<Result *>(data));
            auto *column = result->column.get();
            if (!result->alive->load() || column->generation != result->generation) return G_SOURCE_REMOVE;
            column->items = std::move(result->items);
            column->error = std::move(result->error);
            column->loading = false;
            filter_column(column);
            auto *fw = column->window;
            if (fw->active_column == column) {
                activate_column(column);
                if (!fw->pending_select.empty()) {
                    fs::path target = std::exchange(fw->pending_select, {});
                    for (guint i = 0; i < g_list_model_get_n_items(G_LIST_MODEL(column->store)); ++i) {
                        auto *obj = reinterpret_cast<_SpinelFileObj *>(g_list_model_get_item(G_LIST_MODEL(column->store), i));
                        bool match = obj->item->path == target;
                        g_object_unref(obj);
                        if (match) {
                            gtk_selection_model_select_item(GTK_SELECTION_MODEL(column->selection), i, TRUE);
#if GTK_CHECK_VERSION(4, 12, 0)
                            gtk_list_view_scroll_to(GTK_LIST_VIEW(column->view), i, GTK_LIST_SCROLL_SELECT, nullptr);
#endif
                            break;
                        }
                    }
                }
            }
            if (column->keyboard_focus_pending && fw->active_column == column) {
                column->keyboard_focus_pending = false;
                focus_directory_column(column);
            }
            return G_SOURCE_REMOVE;
        }, result);
    }).detach();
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

gboolean on_key_pressed(GtkEventControllerKey *, guint keyval, guint, GdkModifierType state, gpointer d) {
    auto *fw = static_cast<FilesWin *>(d);
    bool ctrl = (state & GDK_CONTROL_MASK) != 0;
    bool shift = (state & GDK_SHIFT_MASK) != 0;

    GtkWidget *focus = gtk_window_get_focus(fw->win);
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
        if (!sel.empty()) {
            fw->clip_op = ClipOp::Copy;
            fw->clip_paths = std::move(sel);
            if (fw->status_label) {
                gtk_label_set_text(GTK_LABEL(fw->status_label), ("已复制 " + std::to_string(fw->clip_paths.size()) + " 项到剪贴板").c_str());
            }
        }
        return TRUE;
    }
    if (ctrl && (keyval == GDK_KEY_x || keyval == GDK_KEY_X) && !gtk_widget_has_focus(fw->search_entry) && !gtk_widget_has_focus(fw->path_entry)) {
        auto sel = get_selected_paths(fw);
        if (!sel.empty()) {
            fw->clip_op = ClipOp::Cut;
            fw->clip_paths = std::move(sel);
            if (fw->status_label) {
                gtk_label_set_text(GTK_LABEL(fw->status_label), ("已剪切 " + std::to_string(fw->clip_paths.size()) + " 项").c_str());
            }
        }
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
            open_quick_look(fw, target);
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
        g_signal_connect(button, "toggled", G_CALLBACK(+[](GtkToggleButton *button, gpointer data) {
            if (!gtk_toggle_button_get_active(button)) return;
            auto *w = static_cast<FilesWin *>(data);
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

    GtkWidget *term_btn = file_tool_button("utilities-terminal-symbolic", "在当前文件夹打开终端");
    gtk_widget_add_css_class(term_btn, "sf-tool-btn");
    g_signal_connect(term_btn, "clicked", G_CALLBACK(+[](GtkButton *, gpointer d) {
        open_terminal_at(static_cast<FilesWin *>(d)->current_dir);
    }), fw);

    for (GtkWidget *w : {fw->btn_back, fw->btn_fwd, fw->btn_up, fw->crumb_scroll, fw->path_entry,
                         fw->btn_path_edit, fw->search_entry, fw->btn_restore_trash, fw->btn_empty_trash,
                         fw->btn_new_dir, fw->btn_hidden, fw->btn_view_mode, term_btn}) {
        gtk_box_append(GTK_BOX(bar), w);
    }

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
    gtk_box_append(GTK_BOX(body), fw->content_scroll);

    fw->status_label = gtk_label_new("");
    gtk_widget_add_css_class(fw->status_label, "sf-status");
    gtk_widget_set_halign(fw->status_label, GTK_ALIGN_FILL);
    gtk_label_set_xalign(GTK_LABEL(fw->status_label), 0.0f);

    gtk_box_append(GTK_BOX(fw->root), bar);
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
        ++(*w->scan_gen);
        if (w->search_timer) g_source_remove(w->search_timer);
        w->quick_look_win = nullptr;
        for (auto &kv : w->thumb_cache) {
            if (kv.second) g_object_unref(kv.second);
        }
        w->thumb_cache.clear();
        w->thumb_lru.clear();
        w->thumb_inflight.clear();
        delete w;
    }), fw);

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
    if (argc >= 2 && argv[1] && *argv[1]) {
        std::string arg = argv[1];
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
                        targets.emplace_back(path ? path : uri);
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
                    spawn_argv_detached({bin, open_dir.string()});
                } else {
                    // ShowItems / ShowItemProperties: spinels-files opens parent dir and highlights exact file
                    spawn_argv_detached({bin, first});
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
        setenv("GSK_RENDERER", "cairo", 0);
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
