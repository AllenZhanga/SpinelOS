#include <QApplication>
#include <QInputMethodEvent>
#include <QLabel>
#include <QLineEdit>
#include <QLocalServer>
#include <QLocalSocket>
#include <QVBoxLayout>
#include <array>
#include <sys/stat.h>

namespace {
class Field : public QLineEdit {
public:
    QString preedit;
    void inputMethodEvent(QInputMethodEvent *event) override {
        preedit = event->preeditString();
        QLineEdit::inputMethodEvent(event);
    }
};

class Probe : public QWidget {
public:
    std::array<Field *, 2> fields{};
    std::size_t active = 0;
    QLocalServer server;
    explicit Probe(const QString &socket) {
        setWindowTitle(QStringLiteral("Spinel 输入法 · Qt6 集成测试"));
        resize(620, 260);
        auto *layout = new QVBoxLayout(this);
        layout->setContentsMargins(24, 24, 24, 24);
        layout->addWidget(new QLabel(QStringLiteral("Qt 原生文本输入与焦点切换"), this));
        for (auto &field : fields) { field = new Field; layout->addWidget(field); }
        if (!server.listen(socket)) throw std::runtime_error("cannot create Qt editor socket");
        connect(&server, &QLocalServer::newConnection, this, [this] {
            while (auto *connection = server.nextPendingConnection()) {
                connect(connection, &QLocalSocket::disconnected, connection, &QObject::deleteLater);
                connect(connection, &QLocalSocket::readyRead, this, [this, connection] {
                    if (!connection->canReadLine()) return;
                    const auto name = connection->readLine(1024).trimmed();
                    const auto response = command(name).toUtf8() + '\n';
                    connection->write(response); connection->disconnectFromServer();
                });
            }
        });
        show(); fields[0]->setFocus();
    }
    QString command(const QByteArray &name) {
        auto *entry = fields[active];
        if (name == "ready") return isActiveWindow() && entry->hasFocus() ? "1" : "0";
        if (name == "toolkit") return "Qt6";
        if (name == "text") return entry->text();
        if (name == "text1") return fields[0]->text();
        if (name == "text2") return fields[1]->text();
        if (name == "preedit") return entry->preedit;
        if (name == "focus1" || name == "focus2") { active = name == "focus1" ? 0 : 1; fields[active]->setFocus(); }
        else if (name == "clear") entry->clear();
        else if (name == "password" || name == "normal") {
            entry->setEchoMode(name == "password" ? QLineEdit::Password : QLineEdit::Normal);
            entry->setInputMethodHints(name == "password" ? Qt::ImhHiddenText | Qt::ImhSensitiveData : Qt::ImhNone);
            entry->clear(); entry->setFocus();
        } else if (name == "quit") QApplication::quit();
        else return "ERROR";
        return "OK";
    }
};
}

int main(int argc, char **argv) {
    if (argc != 3 || QByteArray(argv[1]) != "--socket") return 2;
    umask(0077);
    qputenv("QT_QPA_PLATFORM", "wayland");
    qputenv("QT_PLUGIN_PATH", SPINEL_IME_QT_PLUGIN_PATH);
    qputenv("QT_IM_MODULE", qEnvironmentVariableIsSet("SPINEL_IME_QT_NATIVE") ? "wayland" : "spinel");
    QApplication application(argc, argv);
    try { Probe probe(QString::fromLocal8Bit(argv[2])); return application.exec(); }
    catch (const std::exception &error) { qCritical("%s", error.what()); return 1; }
}
