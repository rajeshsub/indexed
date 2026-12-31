#include "ui/PathText.h"

#include <utf8proc.h>

#include <QByteArray>

#include <algorithm>

namespace indexed {

namespace {

constexpr char16_t kInvalidByteBase = 0xDC00;  // + the byte, 0x80 to 0xFF

// Calls onChar(codepoint, bytes) for each valid character and onInvalid(byte)
// for each byte that is part of none.
template <typename OnChar, typename OnInvalid>
void ForEachChar(std::string_view text, OnChar onChar, OnInvalid onInvalid) {
    size_t i = 0;
    while (i < text.size()) {
        utf8proc_int32_t codepoint = -1;
        const utf8proc_ssize_t length =
            utf8proc_iterate(reinterpret_cast<const utf8proc_uint8_t*>(text.data() + i),
                             static_cast<utf8proc_ssize_t>(text.size() - i), &codepoint);
        if (length <= 0 || codepoint < 0) {
            onInvalid(static_cast<unsigned char>(text[i]));
            ++i;
            continue;
        }
        onChar(static_cast<char32_t>(codepoint));
        i += static_cast<size_t>(length);
    }
}

void AppendCodepoint(QString& out, char32_t codepoint) {
    // Not QString::fromUcs4, which takes U+FEFF for a byte-order mark and
    // drops it: a different file's name.
    if (QChar::requiresSurrogates(codepoint)) {
        out += QChar(QChar::highSurrogate(codepoint));
        out += QChar(QChar::lowSurrogate(codepoint));
    } else {
        out += QChar(static_cast<char16_t>(codepoint));
    }
}

bool IsControl(char32_t c) {
    return c < 0x20 || c == 0x7F;
}

// Controls, direction marks and overrides, line breaks, and characters that
// take no room (soft hyphen, zero-width space, Hangul filler, word joiner,
// byte-order mark): with one of these, two names can look the same.
bool IsHidden(char32_t c) {
    return (c >= 0x80 && c <= 0x9F) || c == 0xAD || c == 0x061C || c == 0x200B || c == 0x200E ||
           c == 0x200F || (c >= 0x2028 && c <= 0x202E) || (c >= 0x2060 && c <= 0x206F) ||
           c == 0x3164 || c == 0xFEFF;
}

char32_t ControlSymbol(char32_t c) {
    if (c == U'\n') {
        return 0x2424;
    }
    return c == 0x7F ? 0x2421 : 0x2400 + c;
}

bool IsPrintableAscii(std::string_view text) {
    return std::all_of(text.begin(), text.end(), [](char c) { return c >= 0x20 && c < 0x7F; });
}

}  // namespace

QString PathToQString(std::string_view path) {
    QString out;
    out.reserve(static_cast<qsizetype>(path.size()));
    ForEachChar(
        path, [&out](char32_t c) { AppendCodepoint(out, c); },
        [&out](unsigned char byte) {
            out += QChar(static_cast<char16_t>(kInvalidByteBase + byte));
        });
    return out;
}

std::string PathFromQString(const QString& path) {
    std::string out;
    qsizetype textStart = 0;
    const auto flushText = [&](qsizetype end) {
        out += QStringView(path).sliced(textStart, end - textStart).toUtf8().toStdString();
    };
    for (qsizetype i = 0; i < path.size(); ++i) {
        if (path[i].isHighSurrogate()) {
            ++i;  // skip the low surrogate that belongs to it
            continue;
        }
        const char16_t unit = path[i].unicode();
        if (unit >= kInvalidByteBase + 0x80 && unit <= kInvalidByteBase + 0xFF) {
            flushText(i);
            out += static_cast<char>(unit - kInvalidByteBase);
            textStart = i + 1;
        }
    }
    flushText(path.size());
    return out;
}

QString DisplayPath(std::string_view path) {
    if (IsPrintableAscii(path)) {
        return QString::fromLatin1(path.data(), static_cast<qsizetype>(path.size()));
    }
    QString out;
    out.reserve(static_cast<qsizetype>(path.size()));
    ForEachChar(
        path,
        [&out](char32_t c) {
            if (IsControl(c)) {
                AppendCodepoint(out, ControlSymbol(c));
            } else if (IsHidden(c)) {
                out += QStringLiteral("[U+%1]").arg(
                    QString::number(static_cast<uint>(c), 16).toUpper().rightJustified(4, u'0'));
            } else {
                AppendCodepoint(out, c);
            }
        },
        [&out](unsigned char) { out += QChar(QChar::ReplacementCharacter); });
    return out;
}

QUrl FileUrlFromPath(std::string_view path) {
    return QUrl::fromEncoded("file://" +
                             QByteArray(path.data(), static_cast<qsizetype>(path.size()))
                                 .toPercentEncoding(/*exclude=*/"/"));
}

bool IsValidUtf8(std::string_view text) {
    bool valid = true;
    ForEachChar(text, [](char32_t) {}, [&valid](unsigned char) { valid = false; });
    return valid;
}

}  // namespace indexed
