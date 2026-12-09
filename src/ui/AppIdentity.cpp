#include "ui/AppIdentity.h"

#include <QGuiApplication>
#include <QIcon>
#include <QSize>
#include <QString>

namespace indexed {

void ApplyAppIdentity(QGuiApplication& app) {
    QIcon icon;
    for (int side : {16, 32, 48, 64, 128, 256, 512}) {
        icon.addFile(QStringLiteral(":/icons/%1x%1/apps/indexed.png").arg(side), QSize(side, side));
    }
    app.setWindowIcon(icon);
    // packaging/indexed.desktop
    QGuiApplication::setDesktopFileName(QStringLiteral("indexed"));
}

}  // namespace indexed
