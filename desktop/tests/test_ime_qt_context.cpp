#include "ime/qt6_text_context.hpp"
#include <iostream>
#include <stdexcept>

namespace {
void require(bool condition) { if (!condition) throw std::runtime_error("Qt text context invariant failed"); }
void valid(const spinel::ime::QtTextContext &context) {
    require(context.text.size() <= 4000 && !context.text.contains('\0'));
    require(QString::fromUtf8(context.text).toUtf8() == context.text);
    for (const auto position : {context.cursor, context.anchor}) {
        require(position >= 0 && position <= context.text.size());
        require(position == context.text.size() || (static_cast<unsigned char>(context.text[position]) & 0xc0) != 0x80);
    }
}
}

int main() {
    try {
        using spinel::ime::qt_text_context;
        const QString small = QString::fromUtf8("a🙂中文b");
        auto context = qt_text_context(small, 5, 1); valid(context);
        require(context.text == small.toUtf8() && context.cursor == 11 && context.anchor == 1);
        context = qt_text_context(small, 2, 2); valid(context);
        require(context.cursor == 1 && context.anchor == 1); // Middle of a surrogate pair.
        context = qt_text_context(QString::fromUtf8("a\0b", 3), 2, 0); valid(context);
        require(context.text == QString::fromUtf8("a�b").toUtf8() && context.cursor == 4);
        const auto large = QString::fromUtf8("🙂中").repeated(5000);
        for (int cursor = 0; cursor <= large.size(); cursor += 137) {
            for (const auto anchor : {0, cursor, static_cast<int>(large.size())}) valid(qt_text_context(large, cursor, anchor));
        }
        context = qt_text_context(large, large.size(), 0); valid(context);
        require(context.cursor == context.text.size());
        valid(qt_text_context(small, -1, 1000)); valid(qt_text_context({}, 100, -100));
        std::cout << "Qt UTF-16/UTF-8 context bounds and surrogate tests passed\n";
        return 0;
    } catch (const std::exception &error) { std::cerr << error.what() << '\n'; return 1; }
}
