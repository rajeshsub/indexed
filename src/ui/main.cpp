#include <pwd.h>
#include <unistd.h>

#include <QApplication>
#include <QDialog>

#include "indexer/InotifyWatchBudget.h"
#include "indexer/InotifyWatcher.h"
#include "indexer/WalkScanner.h"
#include "platform/HelperLocator.h"
#include "platform/MountEnumerator.h"
#include "search/SearchEngine.h"
#include "settings/Logger.h"
#include "settings/PathUtils.h"
#include "settings/Settings.h"
#include "storage/IndexStore.h"
#include "ui/AppIdentity.h"
#include "ui/FirstRunDialog.h"
#include "ui/MainWindow.h"
#include "ui/UiStallDetector.h"
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <memory>
#include <string>

namespace {

std::string HomeDir() {
    const char* home = std::getenv("HOME");
    if (home != nullptr && home[0] != '\0') {
        return home;
    }
    const passwd* pw = getpwuid(getuid());
    return pw != nullptr ? pw->pw_dir : "/";
}

// pkexec on the installed helper, or nothing when either can't be trusted
// (docs/adr/0018). Looked up on each Elevate, so installing the package while
// indexed runs is picked up.
QStringList HelperCommand() {
    QStringList command;
    for (const std::string& part : indexed::ElevationCommand(indexed::HelperInstallCandidates(),
                                                             indexed::LstatOwnerLookup())) {
        command << QString::fromStdString(part);
    }
    return command;
}

}  // namespace

int main(int argc, char* argv[]) {
    // Qt's GNOME platform theme plugin probes xdg-desktop-portal over D-Bus
    // for dark-mode/font settings during QApplication's constructor. On any
    // system where that portal is absent or misconfigured (common outside a
    // full GNOME session -- XFCE, minimal installs, sandboxes) it fails and
    // logs a "Could not activate remote peer" warning; the failure is
    // harmless and already handled gracefully (indexed just doesn't get
    // portal-sourced theming), so silence only this one log category rather
    // than leaving users to wonder if something broke. Additive: an
    // operator-supplied QT_LOGGING_RULES is preserved, not clobbered.
    const QByteArray existingLoggingRules = qgetenv("QT_LOGGING_RULES");
    qputenv("QT_LOGGING_RULES", existingLoggingRules.isEmpty()
                                    ? QByteArray("qt.qpa.theme.gnome.warning=false")
                                    : existingLoggingRules + ";qt.qpa.theme.gnome.warning=false");

    QApplication app(argc, argv);
    indexed::ApplyAppIdentity(app);

    const indexed::DataDirs dirs = indexed::ResolveDataDirs();
    indexed::EnsureDirectory(std::filesystem::path(dirs.configPath).parent_path().string());
    indexed::EnsureDirectory(std::filesystem::path(dirs.indexPath).parent_path().string());
    indexed::EnsureDirectory(std::filesystem::path(dirs.logPath).parent_path().string());

    const std::string home = HomeDir();
    indexed::Settings settings(dirs.configPath, home);
    settings.Load();
    indexed::Logger logger(dirs.logPath, settings.LogLevel());
    logger.Log("indexed starting");

    if (!settings.FirstRunComplete()) {
        indexed::MountEnumerator mounts;
        indexed::FirstRunDialog firstRun(mounts.Enumerate(), home,
                                         indexed::Settings::DefaultExcludedPaths(home));
        if (firstRun.exec() != QDialog::Accepted) {
            return 0;  // user declined setup; nothing to index yet
        }
        const indexed::FirstRunResult result = firstRun.Result();
        settings.SetSelectedRoots(result.selectedRoots);
        settings.SetExcludedPaths(result.excludedPaths);
        settings.SetReindexIntervalHours(result.reindexIntervalHours);
        settings.SetFirstRunComplete(true);
        settings.Save();
        logger.Log("first-run setup complete");
    }

    indexed::IndexStore store;
    indexed::SearchEngine engine;
    indexed::WalkScanner scanner;

    // One watch budget for every root, so the process as a whole never holds
    // more than half of fs.inotify.max_user_watches (docs/adr/0015).
    auto watchBudget = std::make_shared<indexed::InotifyWatchBudget>(
        indexed::InotifyWatchBudget::FromSystemLimit());
    indexed::MainWindow window(
        settings, store, engine, scanner,
        [watchBudget](const std::string&) -> std::unique_ptr<indexed::IChangeMonitor> {
            return std::make_unique<indexed::InotifyWatcher>(watchBudget);
        },
        indexed::MainWindow::RunFileOperation, HelperCommand, dirs.indexPath, dirs.logPath);
    window.show();

    // Field evidence for docs/adr/0014: any UI-thread freeze over 250 ms is
    // logged with its duration (and once more if still frozen after 5 s).
    indexed::UiStallDetector stallDetector(
        std::chrono::milliseconds(250),
        [&logger](std::chrono::milliseconds duration, bool ongoing) {
            logger.Log(std::string(ongoing ? "UI thread unresponsive for "
                                           : "UI thread was unresponsive for ") +
                           std::to_string(duration.count()) + (ongoing ? " ms so far" : " ms"),
                       indexed::LogLevel::Warning);
        });
    window.StartIndexing(/*force=*/false);

    return app.exec();
}
