#pragma once

#include <QString>
#include <QUrl>

#include <string>
#include <string_view>

namespace indexed {

// A Linux file name is bytes, not text: it may not be valid UTF-8, and it may
// hold characters that don't show. Both matter here, because a row in the
// results is what the user acts on.

// Lossless both ways, for a path that travels through Qt's signals and lists
// and is acted on afterwards. Bytes that aren't UTF-8 become lone surrogates
// (U+DC80 to U+DCFF), which no valid text contains; QString::fromStdString
// would turn them into U+FFFD, the name of a different file.
QString PathToQString(std::string_view path);
std::string PathFromQString(const QString& path);

// For showing, never for acting on: control characters appear as their symbols
// (a newline as U+2424), others that don't show or that reorder the line as
// [U+202E], and bytes that aren't UTF-8 as U+FFFD. Without this a name such as
// "invoice<U+202E>fdp.exe" would read "invoiceexe.pdf". Zero-width joiners are
// left alone: Indic scripts and emoji need them.
QString DisplayPath(std::string_view path);

// The file:// address of `path`, its exact bytes percent-encoded.
// QUrl::fromLocalFile only takes text.
QUrl FileUrlFromPath(std::string_view path);

bool IsValidUtf8(std::string_view text);

}  // namespace indexed
