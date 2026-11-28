#include "text-input-unstable-v3-client-protocol.h"
#include "qt6_text_context.hpp"

#include <QGuiApplication>
#include <QAbstractEventDispatcher>
#include <QInputMethodEvent>
#include <QPointer>
#include <QTextCharFormat>
#include <QTimer>
#include <QWindow>
#include <qpa/qplatforminputcontext.h>
#include <qpa/qplatforminputcontextplugin_p.h>
#include <qpa/qplatformnativeinterface.h>
#include <wayland-client.h>
#include <algorithm>
#include <cstring>

namespace spinel::ime {
namespace {

// A Qt-version-matched adapter only. Conversion, learning, key handling and
// candidate rendering stay in the standalone Spinel service.
class QtInputContext final : public QPlatformInputContext {
    wl_display *display_ = nullptr; // Borrowed from the Qt platform connection.
    wl_event_queue *queue_ = nullptr;
    wl_registry *registry_ = nullptr;
    wl_seat *seat_ = nullptr;
    zwp_text_input_manager_v3 *manager_ = nullptr;
    zwp_text_input_v3 *input_ = nullptr;
    wl_surface *entered_ = nullptr, *enabled_ = nullptr;
    QPointer<QObject> focus_;
    QString preedit_, committed_, current_preedit_;
    int cursor_begin_ = 0, cursor_end_ = 0;
    std::uint32_t serial_ = 0, enabled_serial_ = 0, delete_before_ = 0, delete_after_ = 0;
    bool applying_ = false, initialized_ = false;

    void dispatch() {
        if (!initialized_) initialize();
        // Qt owns reading this shared display. Only dispatch our private queue
        // on the GUI thread; never race Qt's Wayland reader for socket bytes.
        if (queue_) wl_display_dispatch_queue_pending(display_, queue_);
        sync_focus();
    }

    void clear_pending() { preedit_.clear(); committed_.clear(); delete_before_ = delete_after_ = 0; }
    void send_commit() { ++serial_; zwp_text_input_v3_commit(input_); wl_display_flush(display_); }
    void disable() {
        if (enabled_ && input_) { zwp_text_input_v3_disable(input_); send_commit(); }
        enabled_ = nullptr; clear_pending(); current_preedit_.clear();
    }
    void initialize() {
        auto *native = QGuiApplication::platformNativeInterface();
        if (!native) return;
        display_ = static_cast<wl_display *>(native->nativeResourceForIntegration("display"));
        if (!display_) return;
        initialized_ = true;
        queue_ = wl_display_create_queue(display_);
        auto *wrapper = static_cast<wl_display *>(wl_proxy_create_wrapper(display_));
        wl_proxy_set_queue(reinterpret_cast<wl_proxy *>(wrapper), queue_);
        registry_ = wl_display_get_registry(wrapper); wl_proxy_wrapper_destroy(wrapper);
        static const wl_registry_listener registry_listener = {
            .global = +[](void *data, wl_registry *registry, std::uint32_t id, const char *name, std::uint32_t version) {
                auto &self = *static_cast<QtInputContext *>(data);
                if (std::strcmp(name, wl_seat_interface.name) == 0 && !self.seat_) {
                    self.seat_ = static_cast<wl_seat *>(wl_registry_bind(registry, id, &wl_seat_interface, std::min(version, 5u)));
                    static const wl_seat_listener seat_listener = {
                        .capabilities = +[](void *, wl_seat *, std::uint32_t) {}, .name = +[](void *, wl_seat *, const char *) {}
                    };
                    wl_seat_add_listener(self.seat_, &seat_listener, &self);
                } else if (std::strcmp(name, zwp_text_input_manager_v3_interface.name) == 0 && !self.manager_)
                    self.manager_ = static_cast<zwp_text_input_manager_v3 *>(wl_registry_bind(registry, id, &zwp_text_input_manager_v3_interface, 1));
            },
            .global_remove = +[](void *, wl_registry *, std::uint32_t) {}
        };
        wl_registry_add_listener(registry_, &registry_listener, this);
        if (wl_display_roundtrip_queue(display_, queue_) < 0 || !manager_ || !seat_) return;
        input_ = zwp_text_input_manager_v3_get_text_input(manager_, seat_);
        static const zwp_text_input_v3_listener input_listener = {
            .enter = +[](void *data, zwp_text_input_v3 *, wl_surface *surface) {
                auto &self = *static_cast<QtInputContext *>(data); self.entered_ = surface; self.sync_focus();
            },
            .leave = +[](void *data, zwp_text_input_v3 *, wl_surface *) {
                auto &self = *static_cast<QtInputContext *>(data); self.disable(); self.entered_ = nullptr;
            },
            .preedit_string = +[](void *data, zwp_text_input_v3 *, const char *text, std::int32_t begin, std::int32_t end) {
                auto &self = *static_cast<QtInputContext *>(data);
                self.preedit_ = QString::fromUtf8(text); self.cursor_begin_ = begin; self.cursor_end_ = end;
            },
            .commit_string = +[](void *data, zwp_text_input_v3 *, const char *text) {
                static_cast<QtInputContext *>(data)->committed_ += QString::fromUtf8(text);
            },
            .delete_surrounding_text = +[](void *data, zwp_text_input_v3 *, std::uint32_t before, std::uint32_t after) {
                auto &self = *static_cast<QtInputContext *>(data); self.delete_before_ = before; self.delete_after_ = after;
            },
            .done = +[](void *data, zwp_text_input_v3 *, std::uint32_t serial) {
                static_cast<QtInputContext *>(data)->done(serial);
            },
#ifdef ZWP_TEXT_INPUT_V3_ACTION_SINCE_VERSION
            .action = +[](void *, zwp_text_input_v3 *, std::uint32_t, std::uint32_t) {},
            .language = +[](void *, zwp_text_input_v3 *, const char *) {},
            .preedit_hint = +[](void *, zwp_text_input_v3 *, std::uint32_t, std::uint32_t, std::uint32_t) {}
#endif
        };
        zwp_text_input_v3_add_listener(input_, &input_listener, this);
        wl_display_flush(display_);
    }
    void sync_focus() {
        if (!input_) return;
        auto *window = QGuiApplication::focusWindow();
        auto *native = QGuiApplication::platformNativeInterface();
        auto *surface = window && native ? static_cast<wl_surface *>(native->nativeResourceForWindow("surface", window)) : nullptr;
        bool accepts = false;
        if (focus_) { QInputMethodQueryEvent query(Qt::ImEnabled); QCoreApplication::sendEvent(focus_, &query); accepts = query.value(Qt::ImEnabled).toBool(); }
        if (!focus_ || !accepts || !surface || surface != entered_) { disable(); return; }
        if (enabled_ != surface) {
            disable(); zwp_text_input_v3_enable(input_); enabled_ = surface;
            // Advertise every supported feature in every enabling commit.
            // Cached values from the preceding field are not a substitute.
            send_state(ZWP_TEXT_INPUT_V3_CHANGE_CAUSE_OTHER);
            enabled_serial_ = serial_;
        }
    }
    void send_state(std::uint32_t cause) {
        if (!focus_ || !input_ || !enabled_) return;
        QInputMethodQueryEvent query(Qt::ImSurroundingText | Qt::ImCursorPosition | Qt::ImAnchorPosition | Qt::ImHints | Qt::ImCursorRectangle);
        QCoreApplication::sendEvent(focus_, &query);
        const auto hints = static_cast<Qt::InputMethodHints>(query.value(Qt::ImHints).toInt());
        std::uint32_t hint = ZWP_TEXT_INPUT_V3_CONTENT_HINT_NONE, purpose = ZWP_TEXT_INPUT_V3_CONTENT_PURPOSE_NORMAL;
        if (hints & Qt::ImhHiddenText) hint |= ZWP_TEXT_INPUT_V3_CONTENT_HINT_HIDDEN_TEXT;
        if (hints & Qt::ImhSensitiveData) hint |= ZWP_TEXT_INPUT_V3_CONTENT_HINT_SENSITIVE_DATA;
        if (!(hints & Qt::ImhNoPredictiveText)) hint |= ZWP_TEXT_INPUT_V3_CONTENT_HINT_COMPLETION;
        if (hints & Qt::ImhMultiLine) hint |= ZWP_TEXT_INPUT_V3_CONTENT_HINT_MULTILINE;
        if (hints & Qt::ImhHiddenText) purpose = ZWP_TEXT_INPUT_V3_CONTENT_PURPOSE_PASSWORD;
        else if (hints & Qt::ImhDialableCharactersOnly) purpose = ZWP_TEXT_INPUT_V3_CONTENT_PURPOSE_PHONE;
        else if (hints & Qt::ImhEmailCharactersOnly) purpose = ZWP_TEXT_INPUT_V3_CONTENT_PURPOSE_EMAIL;
        else if (hints & Qt::ImhUrlCharactersOnly) purpose = ZWP_TEXT_INPUT_V3_CONTENT_PURPOSE_URL;
        else if (hints & Qt::ImhDigitsOnly) purpose = ZWP_TEXT_INPUT_V3_CONTENT_PURPOSE_DIGITS;
        else if (hints & Qt::ImhFormattedNumbersOnly) purpose = ZWP_TEXT_INPUT_V3_CONTENT_PURPOSE_NUMBER;
        zwp_text_input_v3_set_content_type(input_, hint, purpose);
        QtTextContext surrounding;
        if (!(hints & (Qt::ImhHiddenText | Qt::ImhSensitiveData))) {
            surrounding = qt_text_context(query.value(Qt::ImSurroundingText).toString(),
                query.value(Qt::ImCursorPosition).toInt(), query.value(Qt::ImAnchorPosition).toInt());
        }
        zwp_text_input_v3_set_surrounding_text(input_, surrounding.text.constData(), surrounding.cursor, surrounding.anchor);
        const auto rectangle = QGuiApplication::inputMethod()->inputItemTransform().mapRect(query.value(Qt::ImCursorRectangle).toRectF());
        const auto margins = QGuiApplication::focusWindow()->frameMargins();
        zwp_text_input_v3_set_cursor_rectangle(input_, rectangle.x() + margins.left(), rectangle.y() + margins.top(),
            std::max(1, static_cast<int>(rectangle.width())), std::max(1, static_cast<int>(rectangle.height())));
        zwp_text_input_v3_set_text_change_cause(input_, cause);
        send_commit();
    }
    void done(std::uint32_t serial) {
        if (!enabled_ || !focus_ || static_cast<std::int32_t>(serial - enabled_serial_) < 0) { clear_pending(); return; }
        QList<QInputMethodEvent::Attribute> attributes;
        if (!preedit_.isEmpty()) {
            QTextCharFormat format; format.setFontUnderline(true);
            attributes.append({QInputMethodEvent::TextFormat, 0, static_cast<int>(preedit_.size()), format});
            const auto utf8 = preedit_.toUtf8();
            const auto offset = std::clamp(cursor_begin_, 0, static_cast<int>(utf8.size()));
            attributes.append({QInputMethodEvent::Cursor, static_cast<int>(QString::fromUtf8(utf8.constData(), offset).size()), cursor_begin_ < 0 ? 0 : 1, {}});
        }
        QInputMethodEvent event(preedit_, attributes);
        // Spinel currently commits through commit_string; reject unsupported
        // deletion requests rather than interpreting byte counts as UTF-16.
        if (delete_before_ || delete_after_) { clear_pending(); return; }
        event.setCommitString(committed_);
        current_preedit_ = preedit_;
        clear_pending();
        applying_ = true; QCoreApplication::sendEvent(focus_, &event); applying_ = false;
        send_state(ZWP_TEXT_INPUT_V3_CHANGE_CAUSE_INPUT_METHOD);
    }
public:
    QtInputContext() {
        auto *dispatcher = QAbstractEventDispatcher::instance();
        connect(dispatcher, &QAbstractEventDispatcher::awake, this, [this] { dispatch(); });
        connect(dispatcher, &QAbstractEventDispatcher::aboutToBlock, this, [this] { dispatch(); });
        QTimer::singleShot(0, this, [this] { dispatch(); });
        connect(qGuiApp, &QGuiApplication::focusWindowChanged, this, [this] { disable(); sync_focus(); });
    }
    ~QtInputContext() override {
        disable();
        if (input_) zwp_text_input_v3_destroy(input_);
        if (manager_) zwp_text_input_manager_v3_destroy(manager_);
        if (seat_) wl_seat_release(seat_);
        if (registry_) wl_registry_destroy(registry_);
        if (queue_) { wl_display_flush(display_); wl_event_queue_destroy(queue_); }
    }
    bool isValid() const override { return QGuiApplication::platformName().startsWith("wayland"); }
    bool hasCapability(Capability capability) const override { return capability == HiddenTextCapability; }
    void setFocusObject(QObject *object) override { if (object != focus_) { disable(); focus_ = object; sync_focus(); } }
    void update(Qt::InputMethodQueries) override { if (!applying_) { sync_focus(); send_state(ZWP_TEXT_INPUT_V3_CHANGE_CAUSE_OTHER); } }
    void reset() override {
        const auto old = focus_; disable();
        if (old) { QInputMethodEvent event; applying_ = true; QCoreApplication::sendEvent(old, &event); applying_ = false; }
        sync_focus();
    }
    void commit() override {
        if (focus_ && !current_preedit_.isEmpty()) {
            QInputMethodEvent event; event.setCommitString(current_preedit_);
            applying_ = true; QCoreApplication::sendEvent(focus_, &event); applying_ = false;
        }
        reset();
    }
};
}

class QtInputPlugin final : public QPlatformInputContextPlugin {
    Q_OBJECT
    Q_PLUGIN_METADATA(IID QPlatformInputContextFactoryInterface_iid FILE "qt6_input_context.json")
public:
    QPlatformInputContext *create(const QString &key, const QStringList &) override {
        return key.compare("spinel", Qt::CaseInsensitive) == 0 ? new QtInputContext : nullptr;
    }
};

}  // namespace spinel::ime

#include "qt6_input_context.moc"
