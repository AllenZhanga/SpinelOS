#include "files_clipboard.hpp"
#include "ime_wayland_test_support.hpp"
#include <fstream>
#include <iostream>

using namespace spinel::files;
using namespace spinel::ime::testing;
namespace fs = std::filesystem;
void pump(int milliseconds) {
    const auto end = Clock::now() + std::chrono::milliseconds(milliseconds);
    while (Clock::now() < end) {
        while (g_main_context_iteration(nullptr, FALSE)) {}
        g_usleep(1000);
    }
}
template<class F> void wait_for(F predicate, const char *message) {
    const auto end = Clock::now() + std::chrono::seconds(6);
    while (!predicate() && Clock::now() < end) pump(10);
    require(predicate(), message);
}
std::string command(const std::vector<std::string> &args) {
    std::vector<const char *> argv;
    for (const auto &arg : args) argv.push_back(arg.c_str());
    argv.push_back(nullptr);
    g_autoptr(GSubprocess) child = g_subprocess_newv(argv.data(),
        GSubprocessFlags(G_SUBPROCESS_FLAGS_STDOUT_PIPE | G_SUBPROCESS_FLAGS_STDERR_PIPE), nullptr);
    require(child != nullptr, "cannot start clipboard peer");
    struct Reply { bool done = false, ok = false; std::string text, error; } reply;
    g_subprocess_communicate_utf8_async(child, nullptr, nullptr,
        +[](GObject *object, GAsyncResult *result, gpointer data) {
            auto *reply = static_cast<Reply *>(data);
            g_autofree char *out = nullptr;
            g_autofree char *err = nullptr;
            reply->ok = g_subprocess_communicate_utf8_finish(G_SUBPROCESS(object), result, &out, &err, nullptr);
            reply->text = out ? out : "";
            reply->error = err ? err : "";
            reply->done = true;
        }, &reply);
    wait_for([&] { return reply.done; }, "clipboard peer timed out");
    if (!reply.ok || !g_subprocess_get_successful(child)) {
        std::cerr << args.front() << ": " << reply.error << '\n';
        throw std::runtime_error("clipboard peer failed");
    }
    return reply.text;
}
ClipboardFiles read(GdkClipboard *clipboard, GCancellable *cancel = nullptr, bool expect_error = false) {
    bool done = false;
    ClipboardFiles files;
    std::string error;
    read_files_clipboard(clipboard, cancel, [&](ClipboardFiles result, std::string message) {
        files = std::move(result); error = std::move(message); done = true;
    });
    wait_for([&] { return done; }, "clipboard read timed out");
    require(error.empty() != expect_error, "unexpected clipboard read result");
    return files;
}
void shortcut(Injector &input, unsigned key) {
    input.key(KEY_LEFTCTRL, true); input.tap(key); input.key(KEY_LEFTCTRL, false); pump(180);
}
void open_files(Child &app, const char *binary, const fs::path &directory) {
    app.start_args({binary, directory.string()});
    const fs::path context = fs::path(g_get_user_runtime_dir()) / "spinelos/context/files.json";
    wait_for([&] {
        std::ifstream stream(context);
        const std::string text{std::istreambuf_iterator<char>(stream), {}};
        return text.find(directory.string()) != std::string::npos;
    }, "Files did not finish loading the requested directory");
    pump(300);
}
int main(int argc, char **argv) {
    if (argc != 3) return 2;
    try {
        gtk_init();
        const fs::path root(argv[2]), source = root / "source", target = root / "target";
        fs::create_directories(source); fs::create_directories(target);
        const std::vector<fs::path> paths{source / "资料 % #.txt", source / "line\nbreak.txt"};
        for (const auto &path : paths) std::ofstream(path) << "clipboard file contents";
        std::string error;
        require(parse_files_clipboard("text/uri-list", "file:///tmp/a%20b\r\n#comment\r\nfile:///tmp/a%20b\r\n", error).paths ==
                std::vector<fs::path>{"/tmp/a b"}, "URI decoding/comments/deduplication failed");
        for (const auto &bad : {"https://example.org/file\n", "file://remote/tmp/a\n", "file:///tmp/%xx\n"}) {
            require(parse_files_clipboard("text/uri-list", bad, error).paths.empty() && !error.empty(), "unsafe URI accepted");
        }
        require(parse_files_clipboard("x-special/gnome-copied-files", "move\nfile:///tmp/a\n", error).paths.empty(), "unknown operation accepted");
        require(parse_files_clipboard("text/uri-list", std::string("file:///tmp/a\0b", 15), error).paths.empty(), "NUL accepted");
        Injector input; input.initialize();
        Child source_app; open_files(source_app, argv[1], source);
        shortcut(input, KEY_A); shortcut(input, KEY_C);
        // A separate, toolkit-independent client must see both standard formats.
        auto uris = command({"wl-paste", "--no-newline", "--type", "text/uri-list"});
        auto files = parse_files_clipboard("text/uri-list", uris, error);
        require(error.empty() && files.paths.size() == paths.size(), "Files Ctrl+C did not publish file URIs");
        for (const auto &path : paths)
            require(std::find(files.paths.begin(), files.paths.end(), path) != files.paths.end(), "encoded filename lost");
        auto copied = command({"wl-paste", "--no-newline", "--type", "x-special/gnome-copied-files"});
        require(!parse_files_clipboard("x-special/gnome-copied-files", copied, error).cut, "copy advertised as cut");
        std::cout << "PASS external URI and copy formats" << std::endl;
        Child target_app; open_files(target_app, argv[1], target);
        shortcut(input, KEY_V);
        wait_for([&] { return fs::exists(target / paths.back().filename()); }, "cross-process Files paste failed");
        for (const auto &path : paths) require(fs::exists(path) && fs::exists(target / path.filename()), "copy removed source or omitted file");
        std::cout << "PASS cross-process file paste" << std::endl;

        auto *window = GTK_WINDOW(gtk_window_new()); gtk_window_present(window); pump(250);
        // A real input serial is required to publish a Wayland selection.
        input.tap(KEY_LEFTSHIFT); pump(60);
        auto *clipboard = gtk_widget_get_clipboard(GTK_WIDGET(window));
        require(set_files_clipboard(clipboard, paths, true), "cannot publish cut");
        files = read(clipboard);
        require(files.cut && files.paths == paths && files.owner, "local cut round trip failed");
        fs::rename(paths.front(), root / "moved-one");
        finish_clipboard_cut(clipboard, files);
        auto remaining = read(clipboard);
        require(remaining.cut && remaining.paths == std::vector<fs::path>{paths.back()}, "partial move lost remaining cut files");
        fs::rename(paths.back(), root / "moved-two");
        // A newly created file at the old name must not inherit a completed cut.
        std::ofstream(paths.back()) << "new unrelated source";
        finish_clipboard_cut(clipboard, remaining, true);
        require(!clipboard_has_files(clipboard), "completed move left stale local cut files");
        // An older transfer must never erase a newer text copy.
        gdk_clipboard_set_text(clipboard, "newer text");
        auto *newer = gdk_clipboard_get_content(clipboard);
        finish_clipboard_cut(clipboard, files);
        require(gdk_clipboard_get_content(clipboard) == newer, "cut completion clobbered newer copy");
        g_autoptr(GCancellable) cancel = g_cancellable_new(); g_cancellable_cancel(cancel);
        read(clipboard, cancel, true);
        std::cout << "PASS local cut identity and cancellation" << std::endl;

        // The remote owner supplies a conventional cut payload; Files must
        // honor it, without needing a remembered local copy/cut operation.
        const fs::path incoming = root / "external.txt", destination = root / "incoming";
        std::ofstream(incoming) << "external clipboard"; fs::create_directories(destination);
        g_autofree char *uri = g_filename_to_uri(incoming.c_str(), nullptr, nullptr);
        Child external_owner;
        external_owner.start_args({"/usr/bin/wl-copy", "--foreground", "--type", "x-special/gnome-copied-files", std::string("cut\n") + uri + "\n"});
        pump(150);
        Child incoming_app; open_files(incoming_app, argv[1], destination);
        shortcut(input, KEY_V);
        wait_for([&] { return fs::exists(destination / incoming.filename()) && !fs::exists(incoming); }, "external cut paste failed");
        // Replacing files with text must prevent replaying any old paths.
        Child text_owner;
        text_owner.start_args({"/usr/bin/wl-copy", "--foreground", "--type", "text/plain", "ordinary text"});
        pump(150);
        fs::path empty = root / "empty"; fs::create_directories(empty);
        Child empty_app; open_files(empty_app, argv[1], empty);
        shortcut(input, KEY_V); pump(300);
        require(fs::is_empty(empty), "text clipboard replayed stale file paths");
        gtk_window_destroy(window); pump(20);
        std::cout << "PASS actual Files Ctrl+C/Ctrl+V, external URI peer, cross-process copy/cut, escaped filenames, cancellation and newer clipboard protection\n";
        return 0;
    } catch (const std::exception &error) { std::cerr << error.what() << '\n'; return 1; }
}
