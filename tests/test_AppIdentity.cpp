#include <QFile>
#include <QGuiApplication>
#include <QIcon>
#include <QImage>
#include <QTest>

#include "ui/AppIdentity.h"

namespace {

QString SourcePath(const QString& relative) {
    return QStringLiteral(INDEXED_SOURCE_DIR "/") + relative;
}

}  // namespace

class TestAppIdentity : public QObject {
    Q_OBJECT

private slots:
    void initTestCase();
    void desktopFileNameIsTheShippedDesktopFile();
    void windowIconHasEveryTaskbarSize();
    void windowIconIsTheShippedIcon();
};

void TestAppIdentity::initTestCase() {
    indexed::ApplyAppIdentity(*qGuiApp);
}

// On Wayland the desktop file name is the window's app id: it must name the
// .desktop file packaging installs, whose Icon= names the icon.
void TestAppIdentity::desktopFileNameIsTheShippedDesktopFile() {
    QCOMPARE(QGuiApplication::desktopFileName(), QStringLiteral("indexed"));
    QFile desktopFile(SourcePath("packaging/" + QGuiApplication::desktopFileName() + ".desktop"));
    QVERIFY(desktopFile.open(QIODevice::ReadOnly));
    QVERIFY(desktopFile.readAll().contains("\nIcon=indexed\n"));
}

void TestAppIdentity::windowIconHasEveryTaskbarSize() {
    const QIcon icon = QGuiApplication::windowIcon();
    QVERIFY(!icon.isNull());
    const QList<QSize> sizes = icon.availableSizes();
    for (int side : {16, 32, 48, 64, 128, 256}) {
        QVERIFY2(sizes.contains(QSize(side, side)), qPrintable(QString::number(side)));
    }
}

// The built-in icon is the one packaging ships, not a stale copy.
void TestAppIdentity::windowIconIsTheShippedIcon() {
    const QImage shipped(SourcePath("packaging/icons/hicolor/64x64/apps/indexed.png"));
    QVERIFY(!shipped.isNull());
    const QImage shown = QGuiApplication::windowIcon().pixmap(QSize(64, 64)).toImage();
    // Compared premultiplied, as the icon engine keeps its pixmaps.
    QCOMPARE(shown.convertToFormat(QImage::Format_ARGB32_Premultiplied),
             shipped.convertToFormat(QImage::Format_ARGB32_Premultiplied));
}

QTEST_MAIN(TestAppIdentity)
#include "test_AppIdentity.moc"
