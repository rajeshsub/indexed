// Drives the real MainWindow (docs/adr/0014). The latency test is the audit
// evidence that the UI thread never blocks: every user action that touches
// the index is exercised against a 1M-entry index while a 5 ms timer
// measures the longest gap between event-loop turns.

#include <sys/prctl.h>

#include <QAction>
#include <QDBusConnection>
#include <QDBusContext>
#include <QDesktopServices>
#include <QElapsedTimer>
#include <QHeaderView>
#include <QLabel>
#include <QMessageBox>
#include <QProcess>
#include <QPushButton>
#include <QScrollBar>
#include <QSignalSpy>
#include <QTest>
#include <QTimer>
#include <QUrl>

#include "GapProbe.h"
#include "indexer/IFileSystemScanner.h"
#include "indexer/StatusFile.h"
#include "platform/HelperControl.h"
#include "search/SearchEngine.h"
#include "settings/PathUtils.h"
#include "settings/Settings.h"
#include "storage/IndexSerializer.h"
#include "storage/IndexStore.h"
#include "ui/MainWindow.h"
#include "ui/ResultModel.h"
#include "ui/ResultView.h"
#include "ui/SearchLineEdit.h"
#include <atomic>
#include <chrono>
#include <csignal>
#include <filesystem>
#include <fstream>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <shared_mutex>
#include <string>
#include <thread>
#include <vector>

using namespace indexed;
namespace fs = std::filesystem;

namespace {

// 1M in CI. The 5M manual check in docs/adr/0014 runs this same test with
// INDEXED_LATENCY_ENTRIES=5000000.
const int kEntries = qEnvironmentVariableIntValue("INDEXED_LATENCY_ENTRIES") > 0
                         ? qEnvironmentVariableIntValue("INDEXED_LATENCY_ENTRIES")
                         : 1'000'000;
constexpr qint64 kMaxGapMs = 100;
const std::string kRoot = "/synthetic";
const std::string kExtraRoot = "/extra";
const QString kStubConnection = QStringLiteral("indexed-test-file-manager");

uint64_t NowNs() {
    return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                     std::chrono::system_clock::now().time_since_epoch())
                                     .count());
}

// "item0000042x": no separator characters, so searching for it is a plain
// substring match that hits exactly one file (a name with '_' or '.' would
// be token-matched against thousands).
std::string ItemQuery(int i) {
    std::string digits = std::to_string(i);
    return "item" + std::string(7 - digits.size(), '0') + digits + "x";
}

FileEntry SyntheticEntry(const std::string& root, int i) {
    FileEntry entry;
    entry.name = ItemQuery(i) + ".txt";
    entry.path = root + "/dir_" + std::to_string(i % 1000) + "/" + entry.name;
    entry.size = static_cast<uint64_t>(i);
    entry.lastModified = 1;
    return entry;
}

// Emits kEntries entries for kRoot and 1,000 for any other root, honouring
// cancellation. Can be held mid-scan to observe the window while indexing.
class SyntheticScanner : public IFileSystemScanner {
public:
    bool FastScanAvailable(const std::string&) const override { return false; }
    std::optional<FileEntry> StatPath(const std::string&) const override { return std::nullopt; }
    void Scan(const ScanOptions& options, ScanCallback onEntry, ProgressCallback onProgress,
              const std::atomic<bool>& cancelToken) override {
        ++scans;
        for (const std::string& root : options.rootPaths) {
            const int count = root == kRoot ? kEntries : 1000;
            for (int i = 0; i < count; ++i) {
                if (i % 1000 == 0) {
                    while (hold.load() && !cancelToken.load()) {
                        std::this_thread::sleep_for(std::chrono::milliseconds(1));
                    }
                    if (cancelToken.load()) {
                        return;
                    }
                    onProgress(static_cast<uint64_t>(i), root);
                }
                onEntry(SyntheticEntry(root, i));
            }
        }
        ++completedScans;
    }
    std::atomic<bool> hold{false};
    std::atomic<int> scans{0};
    std::atomic<int> completedScans{0};
};

// Reports that it could watch only part of its root (docs/adr/0015), then
// idles until stopped.
class PartialCoverageMonitor : public IChangeMonitor {
public:
    bool IsAvailable(const std::string&) const override { return true; }
    void StartMonitoring(const MonitorRequest& request,
                         const std::atomic<bool>& stopToken) override {
        MonitorCoverage coverage;
        coverage.complete = false;
        coverage.watchedDirectories = 3;
        request.onCoverage(coverage);
        while (!stopToken.load()) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
    }
};

// Set once a ReportsWhenStoppedMonitor has sent its stop-time report.
std::atomic<bool> g_stopReportSent{false};

// Reports partial coverage only as it is being stopped: a local status that
// lands after the elevated helper has taken over.
class ReportsWhenStoppedMonitor : public IChangeMonitor {
public:
    bool IsAvailable(const std::string&) const override { return true; }
    void StartMonitoring(const MonitorRequest& request,
                         const std::atomic<bool>& stopToken) override {
        request.onCoverage(MonitorCoverage{true, 3});
        while (!stopToken.load()) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        request.onCoverage(MonitorCoverage{false, 3});
        g_stopReportSent.store(true);
    }
};

// Pumps the event loop until `done` or the timeout. `probe`, if given, is
// polled every iteration -- this is the only place GapProbe gets sampled
// from, since it must be sampled from the thread it watches (see
// GapProbe.h), and this loop already runs on the UI thread between every
// processEvents() turn. The limit only tells a wait from a hang, so it is
// longer under AddressSanitizer: there a scan of 1M entries has taken over a
// minute on a slow CI machine.
#ifdef __SANITIZE_ADDRESS__
constexpr int kWaitScale = 4;
#else
constexpr int kWaitScale = 1;
#endif

bool PumpUntil(const std::function<bool()>& done, int timeoutMs = 60000,
               GapProbe* probe = nullptr) {
    QElapsedTimer timer;
    timer.start();
    while (!done()) {
        if (timer.elapsed() > static_cast<qint64>(timeoutMs) * kWaitScale) {
            return false;
        }
        QCoreApplication::processEvents(QEventLoop::AllEvents, 5);
        if (probe != nullptr) {
            probe->Poll();
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
        if (probe != nullptr) {
            probe->Poll();
        }
    }
    return true;
}

QMessageBox* VisibleMessageBox() {
    for (QWidget* widget : QApplication::topLevelWidgets()) {
        if (auto* box = qobject_cast<QMessageBox*>(widget); box != nullptr && box->isVisible()) {
            return box;
        }
    }
    return nullptr;
}

// Answers the next message boxes that appear, in order, with `buttons`
// (works for modal and non-modal boxes alike), recording each box's text.
struct AnsweredBoxes {
    std::vector<QString> texts;
};

std::shared_ptr<AnsweredBoxes> AnswerMessageBoxes(
    std::vector<QMessageBox::StandardButton> buttons) {
    auto answered = std::make_shared<AnsweredBoxes>();
    auto* poll = new QTimer();
    poll->setInterval(5);
    auto lastBox = std::make_shared<QMessageBox*>(nullptr);
    QObject::connect(poll, &QTimer::timeout, [poll, buttons, answered, lastBox]() {
        QMessageBox* box = VisibleMessageBox();
        if (box == nullptr || box == *lastBox) {
            return;
        }
        *lastBox = box;
        answered->texts.push_back(box->text());
        box->button(buttons[answered->texts.size() - 1])->click();
        if (answered->texts.size() == buttons.size()) {
            poll->stop();
            poll->deleteLater();
        }
    });
    poll->start();
    return answered;
}

// A FileManager1 service that accepts ShowItems and never replies: the
// "file manager hung" case. Reveal must fall back after its timeout without
// the UI ever waiting on it.
class HangingFileManager : public QObject, protected QDBusContext {
    Q_OBJECT
    Q_CLASSINFO("D-Bus Interface", "org.freedesktop.FileManager1")
public:
    int calls = 0;
public slots:
    void ShowItems(const QStringList&, const QString&) {
        setDelayedReply(true);
        ++calls;
    }
};

// Intercepts QDesktopServices::openUrl so Reveal/Open never launch a real
// file manager or viewer during tests.
class UrlSink : public QObject {
    Q_OBJECT
public:
    int opened = 0;
public slots:
    void Open(const QUrl&) { ++opened; }
};

}  // namespace

class TestMainWindow : public QObject {
    Q_OBJECT

private slots:
    void initTestCase();
    void cleanupTestCase();
    void init();
    void cleanup();
    void sizeColumnSortPersistsAcrossANewSearch();
    void searchBoxIsDisabledOnlyForRebuildsAndSettingsChanges();
    void decliningElevationReturnsToLocalIndexing();
    void elevatingWithoutAnInstalledHelperExplainsAndRunsNothing();
    void aSettingsChangeSentToAHelperThatExitsIsNotLost();
    void theHelperIsToldThroughItsInputAndStopsWithTheWindow();
    void deletingRefusesAFolderReplacedByALink();
    void trashRefusesANameItCantStore();
    void elevatingDuringTheFirstScanKeepsSearchDisabledUntilAnIndexArrives();
    void trashAndDeleteShowRowsAsPendingThenRemoveThem();
    void automaticReindexRunsWhileOpenWithSearchEnabled();
    void automaticReindexIsLeftToTheHelperWhenElevated();
    void partialLiveCoverageIsShownInTheIndexStatus();
    void helperLiveCoverageIsShownInsteadOfAZeroCount();
    void localStatusesAreIgnoredWhileElevated();
    void newSearchRightAfterALiveRefreshStartsAtTheTop();
    void uiNeverBlocksForMoreThan100Ms();

private:
    // `cat` stands in for the helper: it too runs until its input closes.
    std::unique_ptr<MainWindow> MakeWindow(FileOperationRunner runner,
                                           QStringList helperCommand = {"cat"},
                                           ChangeMonitorFactory monitorFactory = nullptr);
    SearchLineEdit* SearchBox(MainWindow& window) { return window.findChild<SearchLineEdit*>(); }
    ResultModel* Model(MainWindow& window) {
        return qobject_cast<ResultModel*>(window.findChild<ResultView*>()->model());
    }
    ResultView* View(MainWindow& window) { return window.findChild<ResultView*>(); }
    bool WaitForSearchReady(MainWindow& window) {
        return PumpUntil([&]() { return SearchBox(window)->isEnabled(); });
    }
    // Waits for rows matching `query` itself: a refresh of the previous
    // query can still be in flight and must not count as this search's result.
    bool SearchFor(MainWindow& window, const QString& query) {
        SearchBox(window)->setText(query);
        emit SearchBox(window)->SearchRequested(query);
        const std::string needle = query.toStdString();
        return PumpUntil([&]() {
            ResultModel* model = Model(window);
            return model->rowCount() > 0 &&
                   model->EntryAt(0).name.find(needle) != std::string::npos;
        });
    }
    SettingsDialogResult SettingsWithRoots(std::vector<std::string> roots) {
        SettingsDialogResult result;
        result.selectedRoots = std::move(roots);
        result.reindexIntervalHours = 48;
        return result;
    }

    std::string dir_;
    std::string templateIdx_;
    std::string idx_;
    std::string config_;
    std::unique_ptr<Settings> settings_;
    std::unique_ptr<IndexStore> store_;
    SearchEngine engine_;
    SyntheticScanner scanner_;
    UrlSink urls_;
    QProcess busDaemon_;
    HangingFileManager fileManager_;
};

void TestMainWindow::initTestCase() {
    // A private session bus with a FileManager1 that never answers, so
    // Reveal goes through its real asynchronous D-Bus path without touching
    // the desktop's file manager.
    // Dies with the test process, even if the test crashes or times out.
    busDaemon_.setChildProcessModifier([]() { ::prctl(PR_SET_PDEATHSIG, SIGKILL); });
    busDaemon_.start("dbus-daemon", {"--session", "--nofork", "--print-address"});
    QVERIFY2(busDaemon_.waitForStarted(5000) && busDaemon_.waitForReadyRead(5000),
             "dbus-daemon is required (Reveal latency check)");
    const QByteArray busAddress = busDaemon_.readLine().trimmed();
    qputenv("DBUS_SESSION_BUS_ADDRESS", busAddress);
    // The stub gets its own connection, like a real file manager in another
    // process: a call to a service on the caller's own connection is handled
    // locally and would return at once even if the UI made it synchronously.
    QDBusConnection stubBus =
        QDBusConnection::connectToBus(QString::fromUtf8(busAddress), kStubConnection);
    QVERIFY(stubBus.isConnected());
    QVERIFY(stubBus.registerService("org.freedesktop.FileManager1"));
    QVERIFY(stubBus.registerObject("/org/freedesktop/FileManager1", &fileManager_,
                                   QDBusConnection::ExportAllSlots));
    QDesktopServices::setUrlHandler("file", &urls_, "Open");

    dir_ = (fs::temp_directory_path() /
            ("indexed_test_mainwindow_" + std::to_string(QCoreApplication::applicationPid())))
               .string();
    fs::remove_all(dir_);
    fs::create_directories(dir_);
    templateIdx_ = dir_ + "/template.idx";
    IndexPool pool;
    for (int i = 0; i < kEntries; ++i) {
        pool.AddEntry(SyntheticEntry(kRoot, i));
    }
    QVERIFY(IndexSerializer::Save(templateIdx_, pool, NowNs(), 0));
}

// The synthetic index files are large (about 200 MB at 1M entries, over
// 1 GB at 5M) and /tmp is often RAM-backed: never leave them behind.
void TestMainWindow::cleanupTestCase() {
    std::error_code ignored;
    fs::remove_all(dir_, ignored);
    QDBusConnection::disconnectFromBus(kStubConnection);
    busDaemon_.kill();
    busDaemon_.waitForFinished(2000);
}

void TestMainWindow::init() {
    scanner_.hold = false;
    idx_ = dir_ + "/indexed.idx";
    config_ = dir_ + "/indexed.conf";
    fs::remove(config_);
    fs::copy_file(templateIdx_, idx_, fs::copy_options::overwrite_existing);
    settings_ = std::make_unique<Settings>(config_, dir_);
    settings_->Load();
    settings_->SetSelectedRoots({kRoot});
    settings_->SetExcludedPaths({});
    QVERIFY(settings_->Save());
    store_ = std::make_unique<IndexStore>();
}

void TestMainWindow::cleanup() {
    store_.reset();
    settings_.reset();
}

std::unique_ptr<MainWindow> TestMainWindow::MakeWindow(FileOperationRunner runner,
                                                       QStringList helperCommand,
                                                       ChangeMonitorFactory monitorFactory) {
    if (!monitorFactory) {
        // No live monitors: the synthetic roots don't exist on disk.
        monitorFactory = [](const std::string&) { return std::unique_ptr<IChangeMonitor>(); };
    }
    auto window = std::make_unique<MainWindow>(
        *settings_, *store_, engine_, scanner_, std::move(monitorFactory), std::move(runner),
        [helperCommand]() { return helperCommand; }, idx_, dir_ + "/indexed.log");
    window->show();
    return window;
}

// Regression: sorting by Size, then running a *new* search (not just
// re-running the same one), used to silently drop back to engine order
// while the header's sort indicator kept showing Size/Descending as
// active -- so a second click on Size did nothing (OnHeaderClicked only
// flips the arrow the *first* time landing on a column), making it look
// like clicking Size "doesn't work". Reproduced by driving a real mouse
// click on the header, exactly as a user would, not by calling sort()
// directly.
void TestMainWindow::sizeColumnSortPersistsAcrossANewSearch() {
    auto window = MakeWindow(MainWindow::RunFileOperation);
    window->StartIndexing(false);
    QVERIFY(WaitForSearchReady(*window));

    // Sizes deliberately out of name order, so a size sort produces a row
    // order a plain re-search (engine order) would not.
    store_->ApplyAdd(SyntheticEntry(kRoot, 0));  // pads the store so entries exist
    FileEntry small, medium, large;
    small.name = "sortprobe_a.txt";
    small.path = std::string(kRoot) + "/probe/" + small.name;
    small.size = 100;
    medium.name = "sortprobe_b.txt";
    medium.path = std::string(kRoot) + "/probe/" + medium.name;
    medium.size = 500;
    large.name = "sortprobe_c.txt";
    large.path = std::string(kRoot) + "/probe/" + large.name;
    large.size = 900;
    // Insert in an order that is neither size- nor name-sorted, so neither
    // "still name order" nor "still insertion order" would pass by luck.
    store_->ApplyAdd(medium);
    store_->ApplyAdd(small);
    store_->ApplyAdd(large);

    QVERIFY(SearchFor(*window, "sortprobe"));
    QCOMPARE(Model(*window)->rowCount(), 3);

    QHeaderView* header = View(*window)->header();
    const int x = header->sectionViewportPosition(ResultModel::kSize) +
                  header->sectionSize(ResultModel::kSize) / 2;
    QTest::mouseClick(header->viewport(), Qt::LeftButton, Qt::NoModifier,
                      QPoint(x, header->height() / 2));
    QVERIFY(PumpUntil([&]() {
        return header->sortIndicatorSection() == ResultModel::kSize &&
               header->sortIndicatorOrder() == Qt::DescendingOrder;
    }));
    QCOMPARE(Model(*window)->EntryAt(0).sizeBytes, 900u);  // largest first

    // A *different* query, not the same one re-run: SearchCleared then a
    // fresh SearchRequested, the same sequence a user typing a new term
    // produces.
    SearchBox(*window)->clear();
    emit SearchBox(*window)->SearchCleared();
    QTest::qWait(50);
    QVERIFY(SearchFor(*window, "sortprobe"));

    // The header still claims Size/Descending is active...
    QCOMPARE(header->sortIndicatorSection(), static_cast<int>(ResultModel::kSize));
    QCOMPARE(header->sortIndicatorOrder(), Qt::DescendingOrder);
    // ...and the row order must actually match that claim.
    QCOMPARE(Model(*window)->rowCount(), 3);
    QCOMPARE(Model(*window)->EntryAt(0).sizeBytes, 900u);
    QCOMPARE(Model(*window)->EntryAt(1).sizeBytes, 500u);
    QCOMPARE(Model(*window)->EntryAt(2).sizeBytes, 100u);
}

// Test 18
void TestMainWindow::searchBoxIsDisabledOnlyForRebuildsAndSettingsChanges() {
    auto window = MakeWindow(MainWindow::RunFileOperation);
    window->StartIndexing(/*force=*/false);
    QVERIFY(WaitForSearchReady(*window));

    scanner_.hold = true;
    window->StartIndexing(/*force=*/true);
    QVERIFY(PumpUntil([&]() { return !SearchBox(*window)->isEnabled(); }, 5000));
    scanner_.hold = false;
    QVERIFY(WaitForSearchReady(*window));

    scanner_.hold = true;
    window->ApplySettings(SettingsWithRoots({kRoot, kExtraRoot}));
    QVERIFY(PumpUntil([&]() { return !SearchBox(*window)->isEnabled(); }, 5000));
    scanner_.hold = false;
    QVERIFY(WaitForSearchReady(*window));

    // Elevated: a reload of the helper's save swaps in without disabling.
    window->findChild<QAction*>("elevateAction")->trigger();
    QVERIFY(PumpUntil([&]() { return !window->findChild<QAction*>("elevateAction")->isEnabled(); },
                      5000));
    bool everDisabled = false;
    IndexPool helperPool;
    helperPool.AddEntry(SyntheticEntry(kRoot, 7));
    QVERIFY(IndexSerializer::Save(idx_, helperPool, NowNs(), 0));
    const auto reloaded = [&]() {
        everDisabled = everDisabled || !SearchBox(*window)->isEnabled();
        std::shared_lock lock(store_->GetSearchMutex());
        return store_->GetPool().Count() == 1;
    };
    QVERIFY(PumpUntil(reloaded, 10000));
    QElapsedTimer settle;
    settle.start();
    PumpUntil([&]() {
        everDisabled = everDisabled || !SearchBox(*window)->isEnabled();
        return settle.elapsed() > 200;
    });
    QVERIFY(!everDisabled);
}

// Review finding: pkexec starts (QProcess::started) before the password
// prompt; declining makes it exit. The window must go back to indexing
// locally instead of staying "elevated" with no helper.
void TestMainWindow::decliningElevationReturnsToLocalIndexing() {
    auto window = MakeWindow(MainWindow::RunFileOperation, QStringList{"false"});
    window->StartIndexing(false);
    QVERIFY(WaitForSearchReady(*window));
    QAction* elevate = window->findChild<QAction*>("elevateAction");

    elevate->trigger();

    QVERIFY(PumpUntil([&]() { return elevate->isEnabled() && SearchBox(*window)->isEnabled(); },
                      10000));
    QTest::qWait(300);
    QVERIFY(elevate->isEnabled());
    QVERIFY(SearchFor(*window, QString::fromStdString(ItemQuery(9))));
}

// No trusted helper is installed (a build-tree or AppImage GUI without the
// package): Elevate explains what's needed and starts nothing.
void TestMainWindow::elevatingWithoutAnInstalledHelperExplainsAndRunsNothing() {
    auto window = MakeWindow(MainWindow::RunFileOperation, QStringList{});
    window->StartIndexing(false);
    QVERIFY(WaitForSearchReady(*window));
    QAction* elevate = window->findChild<QAction*>("elevateAction");
    const QString elevateText = elevate->text();

    elevate->trigger();

    QMessageBox* box = nullptr;
    QVERIFY(PumpUntil(
        [&]() {
            box = window->findChild<QMessageBox*>();
            return box != nullptr && box->isVisible();
        },
        5000));
    QVERIFY(box->text().contains("package"));
    QCOMPARE(window->findChild<QProcess*>(), nullptr);
    QVERIFY(elevate->isEnabled());
    QCOMPARE(elevate->text(), elevateText);
    QVERIFY(SearchFor(*window, QString::fromStdString(ItemQuery(9))));
    box->close();
}

// The window can't signal a root process, so it writes to the helper's input
// (docs/adr/0019). Closing the window closes that input, which ends the
// helper; before, it kept running as root.
void TestMainWindow::theHelperIsToldThroughItsInputAndStopsWithTheWindow() {
    const std::string record = dir_ + "/helper-input";
    auto window = MakeWindow(
        MainWindow::RunFileOperation,
        QStringList{"sh", "-c", "trap '' HUP USR1 TERM; cat > \"$0\"; echo end >> \"$0\"",
                    QString::fromStdString(record)});
    window->StartIndexing(false);
    QVERIFY(WaitForSearchReady(*window));
    QAction* elevate = window->findChild<QAction*>("elevateAction");
    elevate->trigger();
    QVERIFY(PumpUntil([&]() { return !elevate->isEnabled(); }, 5000));

    window->ApplySettings(SettingsWithRoots({kRoot}));
    for (QAction* action : window->findChildren<QAction*>()) {
        if (action->text() == "Rebuild Index Now") {
            action->trigger();
        }
    }
    const auto recorded = [&]() {
        std::ifstream in(record);
        return std::string(std::istreambuf_iterator<char>(in), {});
    };
    const std::string commands = HelperCommandLine(HelperCommand::ReloadSettings) +
                                 HelperCommandLine(HelperCommand::Reindex);
    QVERIFY(PumpUntil([&]() { return recorded() == commands; }, 5000));

    window.reset();
    QCOMPARE(recorded(), commands + "end\n");
    fs::remove(record);
}

void TestMainWindow::deletingRefusesAFolderReplacedByALink() {
    const std::string base = dir_ + "/swap";
    fs::create_directories(base + "/other");
    std::ofstream(base + "/other/f.txt") << "x";
    fs::create_directory_symlink(base + "/other", base + "/indexed");

    for (const auto type :
         {FileOperation::Type::DeletePermanently, FileOperation::Type::MoveToTrash}) {
        QVERIFY(MainWindow::RunFileOperation({type, base + "/indexed/f.txt"}).has_value());
        QVERIFY(fs::exists(base + "/other/f.txt"));
    }
    fs::remove_all(base);
}

// "caf\xE9.txt" isn't UTF-8: as text it becomes the name of the other file.
void TestMainWindow::trashRefusesANameItCantStore() {
    const std::string base = dir_ + "/names";
    fs::create_directories(base);
    std::ofstream(base + "/caf\xE9.txt") << "x";
    std::ofstream(base + "/caf\uFFFD.txt") << "x";

    QVERIFY(MainWindow::RunFileOperation({FileOperation::Type::MoveToTrash, base + "/caf\xE9.txt"})
                .has_value());
    QVERIFY(fs::exists(base + "/caf\xE9.txt"));
    QVERIFY(fs::exists(base + "/caf\uFFFD.txt"));
    QVERIFY(!MainWindow::RunFileOperation(
                 {FileOperation::Type::DeletePermanently, base + "/caf\xE9.txt"})
                 .has_value());
    QVERIFY(!fs::exists(base + "/caf\xE9.txt"));
    QVERIFY(fs::exists(base + "/caf\uFFFD.txt"));
    fs::remove_all(base);
}

// Review finding: pkexec starts before its password prompt, so a Settings
// change can be sent to a "helper" that then exits without applying
// it. Returning to local indexing must apply it (full rebuild), not reload
// the old index.
void TestMainWindow::aSettingsChangeSentToAHelperThatExitsIsNotLost() {
    auto window = MakeWindow(MainWindow::RunFileOperation, QStringList{"head", "-n1"});
    window->StartIndexing(false);
    QVERIFY(WaitForSearchReady(*window));
    QAction* elevate = window->findChild<QAction*>("elevateAction");
    elevate->trigger();
    QVERIFY(PumpUntil([&]() { return !elevate->isEnabled(); }, 5000));

    window->ApplySettings(SettingsWithRoots({kRoot, kExtraRoot}));  // one line ends `head`

    QVERIFY(PumpUntil([&]() { return elevate->isEnabled(); }, 10000));
    QVERIFY(PumpUntil(
        [&]() {
            std::shared_lock lock(store_->GetSearchMutex());
            return store_->GetPool().Count() == static_cast<size_t>(kEntries) + 1000;
        },
        60000));
}

// Review finding: elevating cancels a first scan that hasn't produced an
// index yet; search must stay disabled until the helper's index arrives.
void TestMainWindow::elevatingDuringTheFirstScanKeepsSearchDisabledUntilAnIndexArrives() {
    fs::remove(idx_);
    auto window = MakeWindow(MainWindow::RunFileOperation);
    scanner_.hold = true;
    window->StartIndexing(false);
    QTest::qWait(200);

    window->findChild<QAction*>("elevateAction")->trigger();
    QVERIFY(PumpUntil([&]() { return !window->findChild<QAction*>("elevateAction")->isEnabled(); },
                      5000));
    QTest::qWait(300);  // the cancelled scan reports "not busy"
    QVERIFY(!SearchBox(*window)->isEnabled());

    IndexPool helperPool;
    helperPool.AddEntry(SyntheticEntry(kRoot, 4));
    QVERIFY(IndexSerializer::Save(idx_, helperPool, NowNs(), 0));
    QVERIFY(PumpUntil([&]() { return SearchBox(*window)->isEnabled(); }, 10000));
    scanner_.hold = false;
}

// Test 19
void TestMainWindow::trashAndDeleteShowRowsAsPendingThenRemoveThem() {
    std::atomic<bool> holdOps{true};
    auto runner = [&holdOps](const FileOperation& op) -> std::optional<std::string> {
        while (holdOps.load()) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        if (op.path.find(ItemQuery(2)) != std::string::npos ||
            op.path.find(ItemQuery(3)) != std::string::npos) {
            return std::string("permission denied");
        }
        return std::nullopt;
    };
    auto window = MakeWindow(runner);
    window->StartIndexing(false);
    QVERIFY(WaitForSearchReady(*window));
    QVERIFY(SearchFor(*window, QString::fromStdString(ItemQuery(1))));
    QCOMPARE(Model(*window)->rowCount(), 1);
    const QString trashed = QString::fromStdString(Model(*window)->FullPath(0));

    // Released from another thread, so a UI that (wrongly) ran the
    // operation itself would stall here rather than deadlock the test.
    std::thread releaser([&holdOps]() {
        std::this_thread::sleep_for(std::chrono::milliseconds(1000));
        holdOps = false;
    });
    emit View(*window)->TrashRequested({trashed});
    const bool pendingRightAway = Model(*window)->rowCount() == 1 && Model(*window)->IsPending(0);
    const bool removed = PumpUntil([&]() { return Model(*window)->rowCount() == 0; }, 10000);
    releaser.join();
    QVERIFY(pendingRightAway);
    QVERIFY(removed);

    // Two failures in one request: one dialog listing both.
    const QString failA = QString::fromStdString(SyntheticEntry(kRoot, 2).path);
    const QString failB = QString::fromStdString(SyntheticEntry(kRoot, 3).path);
    auto answered = AnswerMessageBoxes({QMessageBox::Yes, QMessageBox::Ok});
    emit View(*window)->DeletePermanentlyRequested({failA, failB});
    QVERIFY(PumpUntil([&]() { return answered->texts.size() == 2; }, 10000));
    QVERIFY(answered->texts[1].contains(failA));
    QVERIFY(answered->texts[1].contains(failB));
    QTest::qWait(300);
    QVERIFY(VisibleMessageBox() == nullptr);  // one dialog, not one per failure
}

// G5: the Automatic Reindex fires while the app stays open, as a background
// rebuild that never disables the search box. The clock is passed in.
void TestMainWindow::automaticReindexRunsWhileOpenWithSearchEnabled() {
    settings_->SetReindexIntervalHours(1);
    QVERIFY(settings_->Save());
    auto window = MakeWindow(MainWindow::RunFileOperation);
    window->StartIndexing(false);
    QVERIFY(WaitForSearchReady(*window));
    const int scansBefore = scanner_.scans.load();

    window->RunReindexCheck(NowNs());  // the index was just loaded: not due yet
    QTest::qWait(100);
    QCOMPARE(scanner_.scans.load(), scansBefore);

    const int completedBefore = scanner_.completedScans.load();
    scanner_.hold = true;
    window->RunReindexCheck(NowNs() + 2ULL * 3600ULL * 1'000'000'000ULL);
    QVERIFY(PumpUntil([&]() { return scanner_.scans.load() > scansBefore; }, 5000));
    bool everDisabled = false;
    QElapsedTimer held;
    held.start();
    PumpUntil([&]() {
        everDisabled = everDisabled || !SearchBox(*window)->isEnabled();
        return held.elapsed() > 200;
    });
    scanner_.hold = false;
    QVERIFY(PumpUntil(
        [&]() {
            everDisabled = everDisabled || !SearchBox(*window)->isEnabled();
            return scanner_.completedScans.load() > completedBefore;
        },
        30000));
    QElapsedTimer settle;
    settle.start();
    PumpUntil([&]() {
        everDisabled = everDisabled || !SearchBox(*window)->isEnabled();
        return settle.elapsed() > 300;
    });
    QVERIFY(!everDisabled);
}

// G6
void TestMainWindow::automaticReindexIsLeftToTheHelperWhenElevated() {
    settings_->SetReindexIntervalHours(1);
    QVERIFY(settings_->Save());
    auto window = MakeWindow(MainWindow::RunFileOperation);
    window->StartIndexing(false);
    QVERIFY(WaitForSearchReady(*window));
    window->findChild<QAction*>("elevateAction")->trigger();
    QVERIFY(PumpUntil([&]() { return !window->findChild<QAction*>("elevateAction")->isEnabled(); },
                      5000));
    const int scansBefore = scanner_.scans.load();

    window->RunReindexCheck(NowNs() + 2ULL * 3600ULL * 1'000'000'000ULL);
    QTest::qWait(300);
    QCOMPARE(scanner_.scans.load(), scansBefore);
}

// G7
void TestMainWindow::partialLiveCoverageIsShownInTheIndexStatus() {
    auto window = MakeWindow(MainWindow::RunFileOperation, {"cat"},
                             [](const std::string&) -> std::unique_ptr<IChangeMonitor> {
                                 return std::make_unique<PartialCoverageMonitor>();
                             });
    window->StartIndexing(false);
    QVERIFY(WaitForSearchReady(*window));
    auto* label = window->findChild<QLabel*>("indexStatusLabel");
    QVERIFY(label != nullptr);
    QVERIFY(PumpUntil([&]() { return label->text().contains("live updates partial"); }, 5000));
    QVERIFY(label->toolTip().contains("Elevate"));
}

// P1b (review P1): while elevated, the helper's live coverage shows in the
// index status, and its WatchingForChanges status (which carries no file
// count) no longer turns the summary into "0 files".
void TestMainWindow::helperLiveCoverageIsShownInsteadOfAZeroCount() {
    auto window = MakeWindow(MainWindow::RunFileOperation, {"cat"});
    window->StartIndexing(false);
    QVERIFY(WaitForSearchReady(*window));
    window->findChild<QAction*>("elevateAction")->trigger();
    QVERIFY(PumpUntil([&]() { return !window->findChild<QAction*>("elevateAction")->isEnabled(); },
                      5000));
    auto* label = window->findChild<QLabel*>("indexStatusLabel");
    QVERIFY(label != nullptr);

    IndexerStatus status;
    status.state = IndexerState::WatchingForChanges;
    status.message = "Watching for changes";
    status.locations = {kRoot};
    status.liveCoverageComplete = false;
    status.watchedDirectories = 42;
    {
        std::ofstream out(dir_ + "/indexed.status", std::ios::binary | std::ios::trunc);
        out << SerializeStatus(status);
    }

    QVERIFY(PumpUntil([&]() { return label->text().contains("live updates partial"); }, 5000));
    QVERIFY(!label->text().startsWith("0 files"));

    // An Idle status afterwards (e.g. a reindex finished) keeps the notice.
    IndexerStatus idle;
    idle.state = IndexerState::Idle;
    idle.message = "Idle";
    idle.filesIndexed = 7;
    idle.locations = {kRoot};
    {
        std::ofstream out(dir_ + "/indexed.status", std::ios::binary | std::ios::trunc);
        out << SerializeStatus(idle);
    }
    QTest::qWait(500);
    QVERIFY(label->text().contains("live updates partial"));
    fs::remove(dir_ + "/indexed.status");
}

// R11 (review P10): once the helper runs, a late status from local
// monitoring can't overwrite what the helper reports.
void TestMainWindow::localStatusesAreIgnoredWhileElevated() {
    g_stopReportSent.store(false);
    auto window = MakeWindow(MainWindow::RunFileOperation, {"cat"},
                             [](const std::string&) -> std::unique_ptr<IChangeMonitor> {
                                 return std::make_unique<ReportsWhenStoppedMonitor>();
                             });
    window->StartIndexing(false);
    QVERIFY(WaitForSearchReady(*window));
    auto* label = window->findChild<QLabel*>("indexStatusLabel");
    QTest::qWait(200);
    QVERIFY(!label->text().contains("live updates partial"));

    window->findChild<QAction*>("elevateAction")->trigger();
    QVERIFY(PumpUntil([&]() { return !window->findChild<QAction*>("elevateAction")->isEnabled(); },
                      5000));
    // Local monitoring stops and sends its last status, which is queued to
    // the window.
    QVERIFY(PumpUntil([&]() { return g_stopReportSent.load(); }, 5000));
    QTest::qWait(100);
    QVERIFY(!label->text().contains("live updates partial"));
}

// R12 (review P4): a new search typed while a live refresh of the previous
// one is in flight is a new search: it starts at the top, not at the
// previous query's scroll position.
void TestMainWindow::newSearchRightAfterALiveRefreshStartsAtTheTop() {
    auto window = MakeWindow(MainWindow::RunFileOperation);
    window->StartIndexing(false);
    QVERIFY(WaitForSearchReady(*window));
    QVERIFY(SearchFor(*window, "item0000"));  // 1,000 rows
    ResultView* view = View(*window);
    view->scrollTo(Model(*window)->index(Model(*window)->rowCount() - 1, 0));
    QVERIFY(view->verticalScrollBar()->value() > 0);

    auto* refreshTimer = window->findChild<QTimer*>("liveRefreshTimer");
    QVERIFY(refreshTimer != nullptr);
    // The new search goes out in the same turn as the refresh, so the
    // refresh's results can't arrive in between.
    const QString next = "item00001";  // 100 rows: still taller than the view
    connect(refreshTimer, &QTimer::timeout, window.get(), [&]() {
        SearchBox(*window)->setText(next);
        emit SearchBox(*window)->SearchRequested(next);
    });
    refreshTimer->start(0);
    const std::string needle = next.toStdString();
    QVERIFY(PumpUntil([&]() {
        return Model(*window)->rowCount() > 0 &&
               Model(*window)->EntryAt(0).name.find(needle) != std::string::npos;
    }));
    QTest::qWait(200);

    QCOMPARE(view->verticalScrollBar()->value(), 0);
}

// Test 20: the audit test.
void TestMainWindow::uiNeverBlocksForMoreThan100Ms() {
#if defined(__SANITIZE_ADDRESS__)
    QSKIP(
        "UI timings under AddressSanitizer aren't representative; the debug and release "
        "CI jobs run this check.");
#endif
    auto slowRunner = [](const FileOperation&) -> std::optional<std::string> {
        std::this_thread::sleep_for(std::chrono::milliseconds(300));  // e.g. a cross-drive trash
        return std::nullopt;
    };
    GapProbe probe;
    QStringList failures;
    const auto measure = [&](const char* action, const std::function<void()>& trigger,
                             const std::function<bool()>& done) {
        probe.Start();
        trigger();
        const bool finished = PumpUntil(done, 60000, &probe);
        const qint64 gap = probe.Stop();
        const qint64 descheduled = probe.MaxDescheduledMs();
        qInfo("%-40s longest UI pause %lld ms (descheduled up to %lld ms, not counted)", action,
              static_cast<long long>(gap), static_cast<long long>(descheduled));
        if (!finished) {
            failures << QString("%1: did not finish").arg(action);
        } else if (gap > kMaxGapMs) {
            failures << QString("%1: UI blocked for %2 ms").arg(action).arg(gap);
        }
    };

    std::unique_ptr<MainWindow> window;
    // Done once the search box has been disabled (the work started) and is
    // enabled again (it finished), so the whole operation is measured.
    const auto busyCycle = [&]() {
        auto sawBusy = std::make_shared<bool>(false);
        return [&, sawBusy]() {
            *sawBusy = *sawBusy || !SearchBox(*window)->isEnabled();
            return *sawBusy && SearchBox(*window)->isEnabled();
        };
    };
    measure(
        "startup load",
        [&]() {
            window = MakeWindow(slowRunner);
            window->StartIndexing(false);
        },
        [&]() { return SearchBox(*window)->isEnabled(); });

    measure(
        "typing ten queries",
        [&]() {
            for (const char* query : {"it", "ite", "item", "item0", "item00", "item001", "item0012",
                                      "item00123", "item001234", "item0012345"}) {
                SearchBox(*window)->setText(query);
                emit SearchBox(*window)->SearchRequested(query);
                QCoreApplication::processEvents();
            }
        },
        [&]() {
            return Model(*window)->rowCount() > 0 &&
                   !window->findChild<SearchCoordinator*>()->IsSearching();
        });

    measure("rebuild", [&]() { window->StartIndexing(true); }, busyCycle());

    measure(
        "rebuild again mid-rebuild",
        [&]() {
            window->StartIndexing(true);
            QVERIFY(PumpUntil([&]() { return !SearchBox(*window)->isEnabled(); }, 5000));
            window->StartIndexing(true);
        },
        [&]() { return SearchBox(*window)->isEnabled(); });
    {
        // The cancelled first rebuild was never swapped in: the index is the
        // second one, complete.
        std::shared_lock lock(store_->GetSearchMutex());
        QCOMPARE(store_->GetPool().Count(), static_cast<size_t>(kEntries));
    }

    measure(
        "settings: add a root",
        [&]() { window->ApplySettings(SettingsWithRoots({kRoot, kExtraRoot})); }, busyCycle());

    measure(
        "settings: remove a root", [&]() { window->ApplySettings(SettingsWithRoots({kRoot})); },
        busyCycle());

    QVERIFY(SearchFor(*window, QString::fromStdString(ItemQuery(5))));
    QCOMPARE(Model(*window)->rowCount(), 1);
    const QString trashed = QString::fromStdString(Model(*window)->FullPath(0));
    measure(
        "move to Trash (slow)", [&]() { emit View(*window)->TrashRequested({trashed}); },
        [&]() { return Model(*window)->rowCount() == 0; });

    QVERIFY(SearchFor(*window, QString::fromStdString(ItemQuery(6))));
    QCOMPARE(Model(*window)->rowCount(), 1);
    const QString deleted = QString::fromStdString(Model(*window)->FullPath(0));
    measure(
        "delete permanently (slow)",
        [&]() {
            AnswerMessageBoxes({QMessageBox::Yes});
            emit View(*window)->DeletePermanentlyRequested({deleted});
        },
        [&]() { return Model(*window)->rowCount() == 0; });

    QVERIFY(SearchFor(*window, QString::fromStdString(ItemQuery(8))));
    const QString revealed = QString::fromStdString(Model(*window)->FullPath(0));
    const int openedBefore = urls_.opened;
    const int showItemsBefore = fileManager_.calls;
    measure(
        "reveal (file manager never replies)",
        [&]() { emit View(*window)->RevealRequested(revealed); },
        [&]() { return urls_.opened > openedBefore; });  // the fallback, after the call times out
    QCOMPARE(fileManager_.calls, showItemsBefore + 1);

    std::shared_ptr<AnsweredBoxes> openAnswer;
    measure(
        "open a file that no longer exists",
        [&]() {
            openAnswer = AnswerMessageBoxes({QMessageBox::No});
            emit View(*window)->OpenRequested(QString::fromStdString(dir_ + "/gone.txt"));
        },
        [&]() { return openAnswer->texts.size() == 1; });

    window->findChild<QAction*>("elevateAction")->trigger();
    QVERIFY(PumpUntil([&]() { return !window->findChild<QAction*>("elevateAction")->isEnabled(); },
                      5000));
    // Only the rename is the trigger: the helper writes the file in another
    // process, so copying it must not count as UI time.
    fs::copy_file(templateIdx_, idx_ + ".new", fs::copy_options::overwrite_existing);
    measure(
        "reload the helper's save", [&]() { fs::rename(idx_ + ".new", idx_); },
        [&]() {
            return window->findChild<QLabel*>("indexStatusLabel")
                ->text()
                .contains(QString::fromStdString(FormatFileCount(static_cast<uint64_t>(kEntries))));
        });

    scanner_.hold = false;
    window.reset();
    window = MakeWindow(slowRunner);
    window->StartIndexing(false);
    QVERIFY(WaitForSearchReady(*window));
    window->StartIndexing(true);
    QVERIFY(PumpUntil([&]() { return !SearchBox(*window)->isEnabled(); }, 5000));
    measure(
        "close during a rebuild", [&]() { window->close(); },
        [&]() { return !window->isVisible(); });
    QElapsedTimer teardown;
    teardown.start();
    window.reset();
    qInfo("%-40s %lld ms", "teardown after close", static_cast<long long>(teardown.elapsed()));
    if (teardown.elapsed() > 1000) {
        failures << QString("teardown after close took %1 ms").arg(teardown.elapsed());
    }

    QVERIFY2(failures.isEmpty(), qPrintable(failures.join("; ")));
}

QTEST_MAIN(TestMainWindow)
#include "test_MainWindow.moc"
