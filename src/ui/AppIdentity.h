#pragma once

class QGuiApplication;

namespace indexed {

// Tells the desktop what this app is, so the taskbar and the window switcher
// show its icon rather than a generic one (on Plasma Wayland, a "W"):
// - the window icon, from PNGs built into the binary, so it shows even when
//   no .desktop file is installed (running from the build directory, or an
//   AppImage that was never integrated);
// - the desktop file name, which on Wayland becomes the window's app id, so
//   an installed packaging/indexed.desktop and its Icon= are found.
void ApplyAppIdentity(QGuiApplication& app);

}  // namespace indexed
