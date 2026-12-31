#include <utf8proc.h>

#include <QTest>

#include "ui/PathText.h"
#include <string>

using indexed::DisplayPath;
using indexed::FileUrlFromPath;
using indexed::IsValidUtf8;
using indexed::PathFromQString;
using indexed::PathToQString;

class TestPathText : public QObject {
    Q_OBJECT

private slots:
    void everyByteSurvivesTheRoundTrip_data();
    void everyByteSurvivesTheRoundTrip();
    void everyCharacterSurvivesTheRoundTrip();
    void ordinaryTextIsUnchanged();
    void namesThatDifferInInvalidBytesStayDifferent();
    void hiddenCharactersAreShown_data();
    void hiddenCharactersAreShown();
    void urlCarriesTheExactBytes();
    void validUtf8IsRecognized();
};

void TestPathText::everyByteSurvivesTheRoundTrip_data() {
    QTest::addColumn<QByteArray>("path");
    QTest::newRow("empty") << QByteArray("");
    QTest::newRow("ascii") << QByteArray("/home/user/a.txt");
    QTest::newRow("tamil") << QByteArray("/home/ஸ்ரீ.txt");
    QTest::newRow("emoji, a surrogate pair in Qt") << QByteArray("/a/👩‍👧.png");
    QTest::newRow("latin1") << QByteArray("/a/caf\xE9.txt");
    QTest::newRow("invalid next to a pair") << QByteArray("/a/👩\xFF👧\x80");
    QTest::newRow("an encoded surrogate") << QByteArray("/a/\xED\xB2\x80");
    QTest::newRow("a real replacement character") << QByteArray("/a/\uFFFD");
    QByteArray all;
    for (int byte = 1; byte < 256; ++byte) {
        all += static_cast<char>(byte);
    }
    QTest::newRow("every byte") << all;
}

void TestPathText::everyByteSurvivesTheRoundTrip() {
    QFETCH(QByteArray, path);
    QCOMPARE(QByteArray::fromStdString(PathFromQString(PathToQString(path.toStdString()))), path);
}

// Qt drops a lone U+FEFF in some conversions, which would name another file.
void TestPathText::everyCharacterSurvivesTheRoundTrip() {
    for (char32_t c = 1; c <= 0x10FFFF; ++c) {
        if (c >= 0xD800 && c <= 0xDFFF) {
            continue;
        }
        char bytes[4];
        const auto length = utf8proc_encode_char(static_cast<utf8proc_int32_t>(c),
                                                 reinterpret_cast<utf8proc_uint8_t*>(bytes));
        const std::string name(bytes, static_cast<size_t>(length));
        if (PathFromQString(PathToQString(name)) != name || DisplayPath(name).isEmpty()) {
            QFAIL(qPrintable(QString("U+%1").arg(static_cast<uint>(c), 4, 16)));
        }
    }
}

void TestPathText::ordinaryTextIsUnchanged() {
    for (const char* path :
         {"/home/user/a b.txt", "/home/ஸ்ரீ.txt", "/a/👩‍👧.png", "/a/שלום.txt"}) {
        QCOMPARE(PathToQString(path), QString::fromUtf8(path));
        QCOMPARE(DisplayPath(path), QString::fromUtf8(path));
    }
}

void TestPathText::namesThatDifferInInvalidBytesStayDifferent() {
    QVERIFY(PathToQString("/a/\xE9") != PathToQString("/a/\xE8"));
    QVERIFY(PathToQString("/a/\xE9") != PathToQString("/a/\uFFFD"));
}

void TestPathText::hiddenCharactersAreShown_data() {
    QTest::addColumn<QByteArray>("path");
    QTest::addColumn<QString>("shown");
    QTest::newRow("newline") << QByteArray("a\nb") << QStringLiteral("a\u2424b");
    QTest::newRow("escape") << QByteArray("a\x1B[31m") << QStringLiteral("a\u241B[31m");
    QTest::newRow("delete") << QByteArray("a\x7F") << QStringLiteral("a\u2421");
    QTest::newRow("reversed extension")
        << QByteArray("invoice\u202Efdp.exe") << QString("invoice[U+202E]fdp.exe");
    QTest::newRow("isolate") << QByteArray("a\u2066b") << QString("a[U+2066]b");
    QTest::newRow("line separator") << QByteArray("a\u2028b") << QString("a[U+2028]b");
    QTest::newRow("byte-order mark")
        << QByteArray("report\uFEFF.txt") << QString("report[U+FEFF].txt");
    QTest::newRow("zero-width space") << QByteArray("a\u200Bb") << QString("a[U+200B]b");
    QTest::newRow("next line") << QByteArray("a\u0085b") << QString("a[U+0085]b");
    QTest::newRow("not text") << QByteArray("caf\xE9") << QStringLiteral("caf\uFFFD");
}

void TestPathText::hiddenCharactersAreShown() {
    QFETCH(QByteArray, path);
    QFETCH(QString, shown);
    QCOMPARE(DisplayPath(path.toStdString()), shown);
}

void TestPathText::urlCarriesTheExactBytes() {
    QCOMPARE(FileUrlFromPath("/a b/caf\xE9%41?#\n.txt").toEncoded(),
             QByteArray("file:///a%20b/caf%E9%2541%3F%23%0A.txt"));
    QCOMPARE(FileUrlFromPath("/home/ஸ்ரீ.txt").toLocalFile(), QString::fromUtf8("/home/ஸ்ரீ.txt"));
}

void TestPathText::validUtf8IsRecognized() {
    QVERIFY(IsValidUtf8("/home/ஸ்ரீ.txt"));
    QVERIFY(!IsValidUtf8("/a/caf\xE9.txt"));
}

QTEST_APPLESS_MAIN(TestPathText)
#include "test_PathText.moc"
