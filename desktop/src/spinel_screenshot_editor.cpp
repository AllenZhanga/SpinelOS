#include "screenshot/document.hpp"
#include "screenshot/selection.hpp"
#include "common.hpp"
#include "spinel_dialog.hpp"
#include <gtk/gtk.h>
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <sstream>

using namespace spinel::shot;
namespace {
struct Editor {
    Document document;
    Surface preview;
    std::string output;
    GtkWindow *window = nullptr;
    GtkWidget *canvas = nullptr, *status = nullptr, *undo = nullptr, *redo = nullptr;
    GtkWidget *colors = nullptr, *width = nullptr, *font = nullptr, *blocks = nullptr;
    GtkWidget *width_box = nullptr, *font_box = nullptr, *blocks_box = nullptr;
    GtkWidget *popover = nullptr, *entry = nullptr;
    Tool tool = Tool::Arrow;
    Mark pending;
    Point drag_start, text_at;
    bool drawing = false, saved = false, closing = false, asking = false;
    bool light = true;
};
constexpr int icon_size = 24, control_height = 34, tool_gap = 8, group_gap = 18;
constexpr int bar_vertical = 14, bar_horizontal = 24;
constexpr int canvas_vertical = 22, canvas_horizontal = 26;
const char *palette[] = {"#ff3b30", "#ff9500", "#007aff", "#28a745", "#171717", "#ffffff"};
const char *hints[] = {"拖动绘制箭头", "拖动绘制矩形框", "点击图片添加文字，Enter 确认", "拖动框选需要打码的区域"};
void status(Editor *e, const char *text) { gtk_label_set_text(GTK_LABEL(e->status), text); }
Viewport viewport(Editor *e) {
    return Viewport::fit(gtk_widget_get_width(e->canvas), gtk_widget_get_height(e->canvas),
        e->document.width(), e->document.height(), canvas_horizontal, canvas_vertical);
}
Point bounded(Editor *e, Point p) {
    return {std::clamp(p.x, 0., static_cast<double>(e->document.width())),
            std::clamp(p.y, 0., static_cast<double>(e->document.height()))};
}
Mark mark(Editor *e, Point at) {
    GdkRGBA color{};
    const auto selected = gtk_drop_down_get_selected(GTK_DROP_DOWN(e->colors));
    gdk_rgba_parse(&color, palette[std::min(selected, 5u)]);
    Mark m; m.tool = e->tool; m.from = m.to = at;
    m.red = color.red; m.green = color.green; m.blue = color.blue;
    m.width = gtk_spin_button_get_value(GTK_SPIN_BUTTON(e->width));
    m.font_size = gtk_spin_button_get_value(GTK_SPIN_BUTTON(e->font));
    m.block_size = gtk_spin_button_get_value_as_int(GTK_SPIN_BUTTON(e->blocks));
    return m;
}
void refresh(Editor *e) {
    e->preview = e->document.render();
    gtk_widget_set_sensitive(e->undo, e->document.can_undo());
    gtk_widget_set_sensitive(e->redo, e->document.can_redo());
    status(e, hints[static_cast<int>(e->tool)]);
    gtk_widget_queue_draw(e->canvas);
}
void history(Editor *e, bool redo) {
    if (e->popover && gtk_widget_get_visible(e->popover)) return;
    e->drawing = false;
    if (redo ? e->document.redo() : e->document.undo()) refresh(e);
}
void finish(Editor *e) {
    if (gtk_widget_get_visible(e->popover)) { status(e, "请先确认或取消文字标注。"); return; }
    if (e->drawing) { status(e, "请先完成当前标注。"); return; }
    std::string error;
    if (!e->document.save(e->output, error)) { spinel_show_alert(e->window, "截图保存失败", error); return; }
    e->saved = e->closing = true;
    gtk_window_close(e->window);
}
gboolean close_request(GtkWindow *, gpointer data) {
    auto *e = static_cast<Editor *>(data);
    if (!e->closing && (e->document.can_undo() || gtk_widget_get_visible(e->popover))) {
        if (!e->asking) {
            e->asking = true;
            spinel_show_confirm(e->window, "放弃这张截图？", "当前标注不会保存，截图也不会复制到剪贴板。", "放弃截图",
                SpinelDialogTone::Danger, [e](bool confirmed) {
                    e->asking = false;
                    if (confirmed) { e->closing = true; gtk_window_close(e->window); }
                }, "edit-delete-symbolic", "继续编辑");
        }
        return TRUE;
    }
    if (e->popover) { gtk_widget_unparent(e->popover); e->popover = nullptr; }
    return FALSE;
}
void commit_text(Editor *e) {
    Mark m = mark(e, e->text_at);
    m.tool = Tool::Text;
    m.text = gtk_editable_get_text(GTK_EDITABLE(e->entry));
    if (!e->document.add(std::move(m))) { status(e, "请输入标注文字。"); return; }
    gtk_popover_popdown(GTK_POPOVER(e->popover));
    refresh(e);
    gtk_widget_grab_focus(e->canvas);
}
void draw(GtkDrawingArea *, cairo_t *cr, int width, int height, gpointer data) {
    auto *e = static_cast<Editor *>(data);
    const auto v = Viewport::fit(width, height, e->document.width(), e->document.height(), canvas_horizontal, canvas_vertical);
    const double bg = e->light ? .90 : .075;
    cairo_set_source_rgb(cr, bg, bg, bg); cairo_paint(cr);
    cairo_save(cr);
    cairo_translate(cr, v.x, v.y); cairo_scale(cr, v.scale, v.scale);
    cairo_rectangle(cr, 0, 0, e->document.width(), e->document.height()); cairo_clip(cr);
    cairo_set_source_surface(cr, e->preview.get(), 0, 0); cairo_paint(cr);
    if (e->drawing) {
        if (e->pending.tool == Tool::Mosaic) {
            auto &m = e->pending;
            cairo_rectangle(cr, std::min(m.from.x, m.to.x), std::min(m.from.y, m.to.y),
                std::abs(m.to.x - m.from.x), std::abs(m.to.y - m.from.y));
            cairo_set_source_rgba(cr, .1, .5, 1, .25); cairo_fill_preserve(cr);
            cairo_set_source_rgb(cr, .1, .5, 1); cairo_set_line_width(cr, 2 / v.scale);
            const double dash[] = {5 / v.scale, 4 / v.scale}; cairo_set_dash(cr, dash, 2, 0); cairo_stroke(cr);
        } else draw_vector(cr, e->pending);
    }
    cairo_restore(cr);
}
GtkWidget *tool_icon(Tool tool) {
    const char *names[] = {"spinel-shot-arrow-symbolic", "spinel-shot-rectangle-symbolic",
                           "spinel-shot-text-symbolic", "spinel-shot-mosaic-symbolic"};
    auto *icon = gtk_image_new_from_icon_name(names[static_cast<int>(tool)]);
    gtk_image_set_pixel_size(GTK_IMAGE(icon), icon_size);
    return icon;
}
// Layout spacing belongs to the content box, independent of the GTK theme.
GtkWidget *bar_content(GtkBox *root, const char *css_class) {
    auto *surface = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
    gtk_widget_add_css_class(surface, css_class);
    auto *content = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, group_gap);
    gtk_widget_set_margin_start(content, bar_horizontal); gtk_widget_set_margin_end(content, bar_horizontal);
    gtk_widget_set_margin_top(content, bar_vertical); gtk_widget_set_margin_bottom(content, bar_vertical);
    gtk_box_append(GTK_BOX(surface), content); gtk_box_append(root, surface);
    return content;
}
GtkListItemFactory *color_factory() {
    auto *factory = gtk_signal_list_item_factory_new();
    g_signal_connect(factory, "setup", G_CALLBACK(+[](GtkSignalListItemFactory *, GtkListItem *item, gpointer) {
        auto *box = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
        auto *swatch = gtk_drawing_area_new(); gtk_widget_set_size_request(swatch, 14, 14);
        gtk_widget_set_valign(swatch, GTK_ALIGN_CENTER);
        gtk_drawing_area_set_draw_func(GTK_DRAWING_AREA(swatch), +[](GtkDrawingArea *area, cairo_t *cr, int w, int h, gpointer) {
            const auto index = GPOINTER_TO_UINT(g_object_get_data(G_OBJECT(area), "color-index"));
            GdkRGBA color{}; gdk_rgba_parse(&color, palette[std::min(index, 5u)]);
            gdk_cairo_set_source_rgba(cr, &color); cairo_arc(cr, w / 2., h / 2., 5.5, 0, 2 * G_PI);
            cairo_fill_preserve(cr); cairo_set_source_rgba(cr, 0, 0, 0, .18); cairo_set_line_width(cr, 1); cairo_stroke(cr);
        }, nullptr, nullptr);
        gtk_box_append(GTK_BOX(box), swatch); gtk_box_append(GTK_BOX(box), gtk_label_new(""));
        gtk_list_item_set_child(item, box);
    }), nullptr);
    g_signal_connect(factory, "bind", G_CALLBACK(+[](GtkSignalListItemFactory *, GtkListItem *item, gpointer) {
        auto *box = gtk_list_item_get_child(item);
        auto *swatch = gtk_widget_get_first_child(box);
        g_object_set_data(G_OBJECT(swatch), "color-index", GUINT_TO_POINTER(gtk_list_item_get_position(item)));
        gtk_widget_queue_draw(swatch);
        gtk_label_set_text(GTK_LABEL(gtk_widget_get_next_sibling(swatch)),
            gtk_string_object_get_string(GTK_STRING_OBJECT(gtk_list_item_get_item(item))));
    }), nullptr);
    return factory;
}
GtkWidget *action(const char *label, const char *icon, const char *tip) {
    auto *button = icon ? gtk_button_new_from_icon_name(icon) : gtk_button_new_with_label(label);
    if (icon) {
        gtk_image_set_pixel_size(GTK_IMAGE(gtk_button_get_child(GTK_BUTTON(button))), icon_size);
        gtk_widget_add_css_class(button, "shot-icon");
    } else gtk_widget_add_css_class(button, "shot-action");
    gtk_widget_set_tooltip_text(button, tip);
    gtk_accessible_update_property(GTK_ACCESSIBLE(button), GTK_ACCESSIBLE_PROPERTY_LABEL, tip, -1);
    return button;
}
GtkWidget *spin(const char *name, int low, int high, int value, GtkWidget **control) {
    auto *box = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
    gtk_widget_add_css_class(box, "shot-size");
    gtk_box_append(GTK_BOX(box), gtk_label_new(name));
    *control = gtk_spin_button_new_with_range(low, high, 1);
    gtk_spin_button_set_value(GTK_SPIN_BUTTON(*control), value);
    gtk_editable_set_width_chars(GTK_EDITABLE(*control), 2);
    gtk_widget_set_valign(*control, GTK_ALIGN_CENTER);
    gtk_accessible_update_property(GTK_ACCESSIBLE(*control), GTK_ACCESSIBLE_PROPERTY_LABEL, name, -1);
    gtk_box_append(GTK_BOX(box), *control);
    return box;
}
void activate(GtkApplication *app, gpointer data) {
    auto *e = static_cast<Editor *>(data);
    const auto theme = spinel_load_theme_colors(); e->light = theme.is_light;
    spinel_sync_gtk_color_scheme(gdk_display_get_default(), theme.is_light);
    gtk_icon_theme_add_resource_path(gtk_icon_theme_get_for_display(gdk_display_get_default()),
        "/org/spinelos/screenshot/icons");
    e->window = GTK_WINDOW(gtk_application_window_new(app));
    gtk_window_set_title(e->window, "截图标注");
    gtk_window_set_default_size(e->window, 1050, 660);
    gtk_widget_add_css_class(GTK_WIDGET(e->window), "shot-editor");
    g_signal_connect(e->window, "close-request", G_CALLBACK(close_request), e);
    auto *header = gtk_header_bar_new();
    gtk_header_bar_set_title_widget(GTK_HEADER_BAR(header), gtk_label_new("截图标注"));
    gtk_window_set_titlebar(e->window, header);
    auto *root = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
    gtk_window_set_child(e->window, root);
    auto *bar = bar_content(GTK_BOX(root), "shot-toolbar");
    auto *tools = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, tool_gap);
    gtk_box_append(GTK_BOX(bar), tools);
    GtkToggleButton *first = nullptr;
    const char *names[] = {"箭头", "矩形框", "文字", "马赛克"};
    for (int i = 0; i < 4; ++i) {
        auto *button = GTK_TOGGLE_BUTTON(gtk_toggle_button_new());
        gtk_button_set_child(GTK_BUTTON(button), tool_icon(static_cast<Tool>(i)));
        gtk_widget_add_css_class(GTK_WIDGET(button), "shot-icon");
        gtk_accessible_update_property(GTK_ACCESSIBLE(button), GTK_ACCESSIBLE_PROPERTY_LABEL, names[i], -1);
        if (first) gtk_toggle_button_set_group(button, first); else first = button;
        g_object_set_data(G_OBJECT(button), "shot-tool", GINT_TO_POINTER(i));
        g_signal_connect(button, "toggled", G_CALLBACK((+[](GtkToggleButton *b, gpointer d) {
            if (!gtk_toggle_button_get_active(b)) return;
            auto *e = static_cast<Editor *>(d);
            e->tool = static_cast<Tool>(GPOINTER_TO_INT(g_object_get_data(G_OBJECT(b), "shot-tool")));
            e->drawing = false;
            if (e->popover) gtk_popover_popdown(GTK_POPOVER(e->popover));
            gtk_widget_set_visible(e->width_box, e->tool == Tool::Arrow || e->tool == Tool::Rectangle);
            gtk_widget_set_visible(e->font_box, e->tool == Tool::Text);
            gtk_widget_set_visible(e->blocks_box, e->tool == Tool::Mosaic);
            gtk_widget_set_sensitive(e->colors, e->tool != Tool::Mosaic);
            status(e, hints[static_cast<int>(e->tool)]);
            gtk_widget_queue_draw(e->canvas);
        })), e);
        gtk_widget_set_tooltip_text(GTK_WIDGET(button), (std::string(names[i]) + " · " + hints[i]).c_str());
        gtk_box_append(GTK_BOX(tools), GTK_WIDGET(button));
    }
    auto *divider = gtk_separator_new(GTK_ORIENTATION_VERTICAL);
    gtk_widget_set_size_request(divider, -1, 20); gtk_widget_set_valign(divider, GTK_ALIGN_CENTER);
    gtk_box_append(GTK_BOX(bar), divider);
    auto *properties = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, group_gap);
    gtk_box_append(GTK_BOX(bar), properties);
    const char *colors[] = {"红色", "橙色", "蓝色", "绿色", "黑色", "白色", nullptr};
    e->colors = gtk_drop_down_new_from_strings(colors);
    gtk_widget_add_css_class(e->colors, "shot-color");
    gtk_widget_set_valign(e->colors, GTK_ALIGN_CENTER);
    auto *factory = color_factory();
    gtk_drop_down_set_factory(GTK_DROP_DOWN(e->colors), factory);
    gtk_drop_down_set_list_factory(GTK_DROP_DOWN(e->colors), factory); g_object_unref(factory);
    gtk_accessible_update_property(GTK_ACCESSIBLE(e->colors), GTK_ACCESSIBLE_PROPERTY_LABEL, "标注颜色", -1);
    gtk_box_append(GTK_BOX(properties), e->colors);
    e->width_box = spin("粗细", 1, 16, 3, &e->width);
    e->font_box = spin("字号", 12, 96, 24, &e->font);
    e->blocks_box = spin("块大小", 8, 64, 16, &e->blocks);
    for (auto *box : {e->width_box, e->font_box, e->blocks_box}) gtk_box_append(GTK_BOX(properties), box);
    auto *spacer = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0); gtk_widget_set_hexpand(spacer, TRUE); gtk_box_append(GTK_BOX(bar), spacer);
    e->undo = action(nullptr, "spinel-shot-undo-symbolic", "撤销 (Ctrl+Z)");
    e->redo = action(nullptr, "spinel-shot-redo-symbolic", "重做 (Ctrl+Shift+Z)");
    g_signal_connect(e->undo, "clicked", G_CALLBACK((+[](GtkButton *, gpointer d) { history(static_cast<Editor *>(d), false); })), e);
    g_signal_connect(e->redo, "clicked", G_CALLBACK((+[](GtkButton *, gpointer d) { history(static_cast<Editor *>(d), true); })), e);
    auto *history_buttons = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, tool_gap);
    gtk_box_append(GTK_BOX(history_buttons), e->undo); gtk_box_append(GTK_BOX(history_buttons), e->redo);
    gtk_box_append(GTK_BOX(bar), history_buttons);
    e->canvas = gtk_drawing_area_new();
    gtk_widget_set_hexpand(e->canvas, TRUE); gtk_widget_set_vexpand(e->canvas, TRUE);
    gtk_widget_set_focusable(e->canvas, TRUE); gtk_widget_set_cursor_from_name(e->canvas, "crosshair");
    gtk_accessible_update_property(GTK_ACCESSIBLE(e->canvas), GTK_ACCESSIBLE_PROPERTY_LABEL, "截图标注画布", -1);
    gtk_drawing_area_set_draw_func(GTK_DRAWING_AREA(e->canvas), draw, e, nullptr);
    gtk_box_append(GTK_BOX(root), e->canvas);
    auto *footer = bar_content(GTK_BOX(root), "shot-footer");
    e->status = gtk_label_new(""); gtk_widget_add_css_class(e->status, "shot-status"); gtk_label_set_wrap(GTK_LABEL(e->status), TRUE);
    gtk_label_set_xalign(GTK_LABEL(e->status), 0); gtk_widget_set_hexpand(e->status, TRUE);
    gtk_box_append(GTK_BOX(footer), e->status);
    auto *cancel = action("取消", nullptr, "取消截图");
    auto *save = action("完成", nullptr, "保存标注后的截图 (Ctrl+S)");
    gtk_widget_add_css_class(save, "suggested-action");
    g_signal_connect(cancel, "clicked", G_CALLBACK((+[](GtkButton *, gpointer d) { gtk_window_close(static_cast<Editor *>(d)->window); })), e);
    g_signal_connect(save, "clicked", G_CALLBACK((+[](GtkButton *, gpointer d) { finish(static_cast<Editor *>(d)); })), e);
    auto *actions = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, tool_gap);
    gtk_box_append(GTK_BOX(actions), cancel); gtk_box_append(GTK_BOX(actions), save);
    gtk_box_append(GTK_BOX(footer), actions);
    e->popover = gtk_popover_new(); gtk_widget_set_parent(e->popover, e->canvas);
    auto *text_box = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
    e->entry = gtk_entry_new(); gtk_entry_set_placeholder_text(GTK_ENTRY(e->entry), "输入标注文字，Enter 确认");
    gtk_entry_set_max_length(GTK_ENTRY(e->entry), 2048); gtk_editable_set_width_chars(GTK_EDITABLE(e->entry), 26);
    gtk_accessible_update_property(GTK_ACCESSIBLE(e->entry), GTK_ACCESSIBLE_PROPERTY_LABEL, "标注文字", -1);
    auto *add = action("添加", nullptr, "确认文字标注");
    gtk_box_append(GTK_BOX(text_box), e->entry); gtk_box_append(GTK_BOX(text_box), add);
    gtk_popover_set_child(GTK_POPOVER(e->popover), text_box);
    g_signal_connect(e->entry, "activate", G_CALLBACK((+[](GtkEntry *, gpointer d) { commit_text(static_cast<Editor *>(d)); })), e);
    g_signal_connect(add, "clicked", G_CALLBACK((+[](GtkButton *, gpointer d) { commit_text(static_cast<Editor *>(d)); })), e);
    auto *click = gtk_gesture_click_new(); gtk_gesture_single_set_button(GTK_GESTURE_SINGLE(click), 1);
    g_signal_connect(click, "released", G_CALLBACK((+[](GtkGestureClick *, int, double x, double y, gpointer d) {
        auto *e = static_cast<Editor *>(d); if (e->tool != Tool::Text) return;
        Point p = viewport(e).image({x, y});
        if (p.x < 0 || p.y < 0 || p.x >= e->document.width() || p.y >= e->document.height()) return;
        e->text_at = p; gtk_editable_set_text(GTK_EDITABLE(e->entry), "");
        GdkRectangle anchor{static_cast<int>(x), static_cast<int>(y), 1, 1};
        gtk_popover_set_pointing_to(GTK_POPOVER(e->popover), &anchor);
        gtk_popover_popup(GTK_POPOVER(e->popover)); gtk_widget_grab_focus(e->entry);
    })), e);
    gtk_widget_add_controller(e->canvas, GTK_EVENT_CONTROLLER(click));
    auto *drag = gtk_gesture_drag_new(); gtk_gesture_single_set_button(GTK_GESTURE_SINGLE(drag), 1);
    g_signal_connect(drag, "drag-begin", G_CALLBACK((+[](GtkGestureDrag *, double x, double y, gpointer d) {
        auto *e = static_cast<Editor *>(d); if (e->tool == Tool::Text) return;
        const auto p = viewport(e).image({x, y});
        if (p.x < 0 || p.y < 0 || p.x >= e->document.width() || p.y >= e->document.height()) return;
        e->drag_start = {x, y}; e->pending = mark(e, p); e->drawing = true; gtk_widget_grab_focus(e->canvas);
    })), e);
    g_signal_connect(drag, "drag-update", G_CALLBACK((+[](GtkGestureDrag *, double dx, double dy, gpointer d) {
        auto *e = static_cast<Editor *>(d); if (!e->drawing) return;
        e->pending.to = bounded(e, viewport(e).image({e->drag_start.x + dx, e->drag_start.y + dy}));
        gtk_widget_queue_draw(e->canvas);
    })), e);
    g_signal_connect(drag, "drag-end", G_CALLBACK((+[](GtkGestureDrag *, double dx, double dy, gpointer d) {
        auto *e = static_cast<Editor *>(d); if (!e->drawing) return;
        e->pending.to = bounded(e, viewport(e).image({e->drag_start.x + dx, e->drag_start.y + dy}));
        e->drawing = false;
        if (e->document.add(e->pending)) refresh(e); else gtk_widget_queue_draw(e->canvas);
    })), e);
    gtk_widget_add_controller(e->canvas, GTK_EVENT_CONTROLLER(drag));
    auto *keys = gtk_event_controller_key_new();
    g_signal_connect(keys, "key-pressed", G_CALLBACK((+[](GtkEventControllerKey *, guint key, guint, GdkModifierType mods, gpointer d) -> gboolean {
        auto *e = static_cast<Editor *>(d);
        if (key == GDK_KEY_Escape) {
            if (gtk_widget_get_visible(e->popover)) gtk_popover_popdown(GTK_POPOVER(e->popover));
            else if (e->drawing) { e->drawing = false; gtk_widget_queue_draw(e->canvas); }
            else gtk_window_close(e->window);
            return TRUE;
        }
        if ((mods & (GDK_CONTROL_MASK | GDK_ALT_MASK | GDK_SUPER_MASK)) != GDK_CONTROL_MASK) return FALSE;
        key = gdk_keyval_to_lower(key);
        if (key == GDK_KEY_s) { finish(e); return TRUE; }
        if (GTK_IS_EDITABLE(gtk_window_get_focus(e->window))) return FALSE;
        if (key == GDK_KEY_z || key == GDK_KEY_y) { history(e, key == GDK_KEY_y || (mods & GDK_SHIFT_MASK)); return TRUE; }
        return FALSE;
    })), e);
    gtk_widget_add_controller(GTK_WIDGET(e->window), keys);
    auto *css = gtk_css_provider_new();
    const std::string background = e->light ? "#f5f7fb" : "#111827";
    const std::string card = e->light ? "#ffffff" : "#192338";
    const std::string border = e->light ? "rgba(15,23,42,.12)" : "rgba(255,255,255,.14)";
    std::ostringstream style;
    style << "window.shot-editor, window.shot-editor headerbar { background:" << background << "; color:" << theme.fg << "; }"
        << "window.shot-editor { font-size:13px; }"
        << "window.shot-editor .shot-toolbar { border-bottom:1px solid " << border << "; }"
        << "window.shot-editor .shot-footer { border-top:1px solid " << border << "; }"
        << "window.shot-editor .shot-status, window.shot-editor .shot-size label { color:" << theme.muted << "; font-size:12px; }"
        << "window.shot-editor .shot-icon { min-width:" << control_height - 2 << "px; min-height:" << control_height - 2 << "px; padding:0; border:1px solid transparent; border-radius:8px; background-image:none; background-color:transparent; box-shadow:none; }"
        << "window.shot-editor .shot-icon:hover { background-color:alpha(" << theme.accent << ",.08); }"
        << "window.shot-editor .shot-icon:checked { background-color:alpha(" << theme.accent << ",.12); border-color:alpha(" << theme.accent << ",.25); color:" << theme.accent << "; }"
        << "window.shot-editor .shot-icon:disabled { opacity:.35; }"
        << "window.shot-editor .shot-icon:focus-visible { outline:2px solid " << theme.accent << "; outline-offset:2px; }"
        << "window.shot-editor .shot-action, window.shot-editor .shot-color > button { min-height:32px; padding:0 14px; border-radius:8px; background-image:none; box-shadow:none; }"
        << "window.shot-editor .shot-action:not(.suggested-action), window.shot-editor .shot-color > button { background-color:" << card << "; border:1px solid " << border << "; }"
        << "window.shot-editor .shot-action.suggested-action { background-color:" << theme.accent << "; border:1px solid " << theme.accent << "; color:#fff; }"
        << "window.shot-editor .shot-color > button { padding:0 10px; }"
        << "window.shot-editor .shot-color arrow { min-width:14px; min-height:14px; -gtk-icon-size:14px; }"
        << "window.shot-editor .shot-color:disabled { opacity:.45; }"
        << "window.shot-editor .shot-size spinbutton { min-height:32px; border:1px solid " << border << "; border-radius:8px; background-color:" << card << "; box-shadow:none; }"
        << "window.shot-editor .shot-size spinbutton text { padding:0 6px; min-width:26px; background:transparent; }"
        << "window.shot-editor .shot-size spinbutton button { min-width:20px; min-height:0; padding:0 2px; border:0; border-left:1px solid " << border << "; border-radius:0; background:transparent; box-shadow:none; }"
        << "window.shot-editor .shot-size spinbutton button image { -gtk-icon-size:14px; }";
    gtk_css_provider_load_from_string(css, style.str().c_str());
    gtk_style_context_add_provider_for_display(gdk_display_get_default(), GTK_STYLE_PROVIDER(css), GTK_STYLE_PROVIDER_PRIORITY_APPLICATION);
    g_object_unref(css);
    gtk_toggle_button_set_active(first, TRUE); refresh(e);
    gtk_window_present(e->window);
}
}
int main(int argc, char **argv) {
    if (argc == 4 && std::string(argv[1]) == "--select-area") {
        ensure_display_env();
        return select_frozen_area(argv[2], argv[3]);
    }
    if (argc == 2 && std::string(argv[1]) == "--licenses") {
        g_autoptr(GBytes) license = g_resources_lookup_data("/org/spinelos/screenshot/LICENSE", G_RESOURCE_LOOKUP_FLAGS_NONE, nullptr);
        if (!license) return 1;
        gsize size = 0; const auto *text = static_cast<const char *>(g_bytes_get_data(license, &size));
        std::fwrite(text, 1, size, stdout); return 0;
    }
    if (argc == 2 && std::string(argv[1]) == "--help") { std::puts("Usage: spinel-screenshot-editor [--select-area] INPUT.png OUTPUT.png\nExit 0: saved; 2: canceled; 1: failed.\n--licenses: bundled icon license notices."); return 0; }
    if (argc != 3) { std::fputs("Usage: spinel-screenshot-editor INPUT.png OUTPUT.png\n", stderr); return 1; }
    Editor editor; editor.output = argv[2];
    std::string error;
    if (!editor.document.load(argv[1], error)) { std::fprintf(stderr, "%s\n", error.c_str()); return 1; }
    ensure_display_env();
    const char *wlr = std::getenv("WLR_RENDERER");
    if (wlr && std::string(wlr) == "pixman") {
        setenv("GSK_RENDERER", "cairo", 1);
    } else {
        setenv("GSK_RENDERER", "gl", 0);
    }
    auto *app = gtk_application_new("org.spinelos.Screenshot", G_APPLICATION_NON_UNIQUE);
    g_signal_connect(app, "activate", G_CALLBACK(activate), &editor);
    const int result = g_application_run(G_APPLICATION(app), 1, argv);
    g_object_unref(app);
    return editor.saved ? 0 : result ? 1 : 2;
}
