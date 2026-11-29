#pragma once

#include <QByteArray>
#include <QString>
#include <QStringView>
#include <algorithm>
#include <limits>

namespace spinel::ime {

struct QtTextContext { QByteArray text; int cursor = 0, anchor = 0; };

// Limit conversion work before allocating UTF-8, then clip at code point
// boundaries to the protocol's 4000-byte bound. Qt positions count UTF-16.
inline QtTextContext qt_text_context(const QString &source, int cursor, int anchor) {
    const int length = static_cast<int>(std::min<qsizetype>(source.size(), std::numeric_limits<int>::max()));
    const auto boundary = [&](int position) {
        position = std::clamp(position, 0, length);
        return position > 0 && position < length && source[position].isLowSurrogate() && source[position - 1].isHighSurrogate() ? position - 1 : position;
    };
    cursor = boundary(cursor); anchor = boundary(anchor);
    const int first = boundary(std::max(0, cursor - 3000));
    const int last = boundary(static_cast<int>(std::min<qsizetype>(length, static_cast<qsizetype>(first) + 4000)));
    QString window = source.mid(first, last - first);
    window.replace(QChar::Null, QChar::ReplacementCharacter);
    const auto bytes = window.toUtf8();
    cursor = QStringView(window).first(cursor - first).toUtf8().size();
    anchor = QStringView(window).first(std::clamp(anchor - first, 0, static_cast<int>(window.size()))).toUtf8().size();
    int begin = std::max(0, cursor - 3000);
    while (begin < bytes.size() && (static_cast<unsigned char>(bytes[begin]) & 0xc0) == 0x80) ++begin;
    int end = std::min(begin + 4000, static_cast<int>(bytes.size()));
    while (end < bytes.size() && (static_cast<unsigned char>(bytes[end]) & 0xc0) == 0x80) --end;
    return {bytes.mid(begin, end - begin), std::clamp(cursor - begin, 0, end - begin), std::clamp(anchor - begin, 0, end - begin)};
}

}  // namespace spinel::ime
