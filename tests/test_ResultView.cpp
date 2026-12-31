#include <QApplication>
#include <QClipboard>
#include <QElapsedTimer>
#include <QHeaderView>
#include <QMimeData>
#include <QProxyStyle>
#include <QScrollBar>
#include <QSignalSpy>
#include <QTest>
#include <QUrl>

#include "ui/PathText.h"
#include "ui/ResultView.h"
#include <string>

using indexed::DisplayEntry;
using indexed::PathFromQString;
using indexed::ResultModel;
using indexed::ResultView;

namespace {

DisplayEntry MakeEntry(const std::string& name, const std::string& parentDir, uint64_t size,
                       uint64_t mtimeNs) {
    DisplayEntry e;
    e.name = name;
    e.parentDir = parentDir;
    e.sizeBytes = size;
    e.lastModifiedNs = mtimeNs;
    e.sizeText = std::to_string(size) + " B";
    e.dateText = "2024-01-01 00:00";
    return e;
}

std::vector<DisplayEntry> ThreeEntries() {
    return {
        MakeEntry("alpha.txt", "/home/user", 100, 3'000'000'000ULL),
        MakeEntry("beta.txt", "/home/user/docs", 900, 1'000'000'000ULL),
        MakeEntry("gamma.txt", "/", 50, 2'000'000'000ULL),
    };
}

// `count` files with only ten distinct sizes, so a Size sort has many ties,
// and enough rows to scroll a 300-pixel-high view.
std::vector<DisplayEntry> ManyEntries(int count) {
    std::vector<DisplayEntry> entries;
    entries.reserve(static_cast<size_t>(count));
    for (int i = 0; i < count; ++i) {
        entries.push_back(
            MakeEntry("file" + std::to_string(1000 + i) + ".txt", "/data/d" + std::to_string(i % 7),
                      static_cast<uint64_t>(100 * (1 + i % 10)), static_cast<uint64_t>(i)));
    }
    return entries;
}

bool IsSortedBySizeDescending(const ResultModel& model) {
    for (int row = 1; row < model.rowCount(); ++row) {
        if (model.EntryAt(row - 1).sizeBytes < model.EntryAt(row).sizeBytes) {
            return false;
        }
    }
    return true;
}

QString TopVisiblePath(const ResultView& view) {
    return view.FullPathForRow(view.indexAt(QPoint(1, 1)).row());
}

QStringList Sorted(QStringList paths) {
    paths.sort();
    return paths;
}

// A double-click as the platform delivers it: press, release, double-click,
// release. QTest::mouseDClick on a QWidget sends only the double-click event,
// which QTreeView treats as a fresh press when no press on the same index
// preceded it, so it never emits doubleClicked on its own.
void DoubleClick(QWidget* viewport, QPoint pos) {
    QTest::mouseClick(viewport, Qt::LeftButton, Qt::NoModifier, pos);
    QTest::mouseDClick(viewport, Qt::LeftButton, Qt::NoModifier, pos);
    QTest::mouseRelease(viewport, Qt::LeftButton, Qt::NoModifier, pos);
}

// What KDE's "single-click to open files" setting gives every item view:
// the style asks for activation on a single click.
class SingleClickActivationStyle : public QProxyStyle {
public:
    int styleHint(StyleHint hint, const QStyleOption* option, const QWidget* widget,
                  QStyleHintReturn* returnData) const override {
        if (hint == QStyle::SH_ItemView_ActivateItemOnSingleClick) {
            return 1;
        }
        return QProxyStyle::styleHint(hint, option, widget, returnData);
    }
};

}  // namespace

class TestResultView : public QObject {
    Q_OBJECT

private slots:
    void columnWidthsMatchSpec();
    void viewBehaviorFlagsMatchSpec();
    void fullPathJoinsParentDirAndName();
    void fullPathCollapsesRootSlash();
    void selectedFullPathsFollowSelection();
    void enterEmitsOpenRequestedForSingleSelection();
    void enterWithMultiSelectionEmitsNothing();
    void ctrlEnterEmitsRevealRequested();
    void ctrlCPutsFileObjectMimeOnClipboard();
    void ctrlXPutsCutMarkerOnClipboard();
    void copyMimeCarriesAllSelectedUris();
    void contextCopyAndCutMatchKeyboard();
    void deleteEmitsTrashRequested();
    void shiftDeleteEmitsDeletePermanentlyRequested();
    void contextMenuHasExpectedActions();
    void contextMenuOpenDisabledForMultiSelection();
    void dragMimeDataIsFileObjectPayload();
    void dragInitiationPreconditionsHold();
    void viewIsDragOnly();
    void sizeHeaderFirstClickSortsDescending();
    void restoreSelectionFollowsRowsByPathAcrossReset();
    void restoreSelectionDropsRowsThatVanished();
    void restoreSelectionReinstatesKeyboardFocus();
    void liveRefreshWithSameRowsDoesNothing();
    void liveRefreshWithChangedRowsKeepsSortSelectionAndTopRow();
    void liveRefreshWhoseTopFileVanishedKeepsScrollValue();
    void newSearchUnderASortIsSortedAfterOneReset();
    void liveRefreshRestoresALargeSelectionQuickly();
    void liveRefreshAtTheTopStaysAtTheTopAndShowsNewRows();
    void newSearchClearsSelectionAndStartsAtTop();
    void doubleClickOnARowEmitsOpenRequested();
    void doubleClickBelowTheLastRowEmitsNothing();
    void singleClickSelectsWithoutOpening();
    void actionsUseTheExactNameWhenItIsNotText();
    void rowsShowHiddenCharacters();

private:
    // Fresh view+model wired together, populated with ThreeEntries().
    ResultView* NewPopulatedView();
    // Fresh 600x300 view+model populated with `entries` and shown; callers
    // wait for it to be exposed.
    ResultView* NewShownView(const std::vector<DisplayEntry>& entries);

    std::vector<QObject*> owned_;
};

ResultView* TestResultView::NewPopulatedView() {
    auto* model = new ResultModel(this);
    model->SetEntries(ThreeEntries());
    auto* view = new ResultView;
    view->resize(800, 400);
    view->SetResultModel(model);
    owned_.push_back(view);
    return view;
}

ResultView* TestResultView::NewShownView(const std::vector<DisplayEntry>& entries) {
    auto* model = new ResultModel(this);
    model->SetEntries(entries);
    auto* view = new ResultView;
    view->resize(600, 300);
    view->SetResultModel(model);
    view->show();
    owned_.push_back(view);
    return view;
}

void TestResultView::columnWidthsMatchSpec() {
    ResultView* view = NewPopulatedView();
    QCOMPARE(view->columnWidth(ResultModel::kName), 250);
    QCOMPARE(view->columnWidth(ResultModel::kPath), 350);
    QCOMPARE(view->columnWidth(ResultModel::kSize), 90);
    QCOMPARE(view->columnWidth(ResultModel::kDateModified), 140);
}

void TestResultView::viewBehaviorFlagsMatchSpec() {
    ResultView* view = NewPopulatedView();
    QCOMPARE(view->selectionBehavior(), QAbstractItemView::SelectRows);
    QCOMPARE(view->selectionMode(), QAbstractItemView::ExtendedSelection);
    QVERIFY(view->alternatingRowColors());
    QVERIFY(view->isSortingEnabled());
    QVERIFY(!view->rootIsDecorated());
    QVERIFY(view->header()->sectionsMovable());
    QVERIFY(view->dragEnabled());
}

void TestResultView::fullPathJoinsParentDirAndName() {
    ResultView* view = NewPopulatedView();
    QCOMPARE(view->FullPathForRow(0), QString("/home/user/alpha.txt"));
}

void TestResultView::fullPathCollapsesRootSlash() {
    ResultView* view = NewPopulatedView();
    QCOMPARE(view->FullPathForRow(2), QString("/gamma.txt"));
}

void TestResultView::selectedFullPathsFollowSelection() {
    ResultView* view = NewPopulatedView();
    view->selectionModel()->select(view->model()->index(0, 0),
                                   QItemSelectionModel::Select | QItemSelectionModel::Rows);
    view->selectionModel()->select(view->model()->index(2, 0),
                                   QItemSelectionModel::Select | QItemSelectionModel::Rows);
    const QStringList paths = view->SelectedFullPaths();
    QCOMPARE(paths.size(), 2);
    QVERIFY(paths.contains("/home/user/alpha.txt"));
    QVERIFY(paths.contains("/gamma.txt"));
}

void TestResultView::enterEmitsOpenRequestedForSingleSelection() {
    ResultView* view = NewPopulatedView();
    QSignalSpy spy(view, &ResultView::OpenRequested);
    view->setCurrentIndex(view->model()->index(1, 0));
    QTest::keyClick(view, Qt::Key_Return);
    QCOMPARE(spy.count(), 1);
    QCOMPARE(spy.at(0).at(0).toString(), QString("/home/user/docs/beta.txt"));
}

void TestResultView::enterWithMultiSelectionEmitsNothing() {
    ResultView* view = NewPopulatedView();
    QSignalSpy spy(view, &ResultView::OpenRequested);
    view->selectionModel()->select(view->model()->index(0, 0),
                                   QItemSelectionModel::Select | QItemSelectionModel::Rows);
    view->selectionModel()->select(view->model()->index(1, 0),
                                   QItemSelectionModel::Select | QItemSelectionModel::Rows);
    QTest::keyClick(view, Qt::Key_Return);
    QCOMPARE(spy.count(), 0);
}

void TestResultView::ctrlEnterEmitsRevealRequested() {
    ResultView* view = NewPopulatedView();
    QSignalSpy spy(view, &ResultView::RevealRequested);
    view->setCurrentIndex(view->model()->index(0, 0));
    QTest::keyClick(view, Qt::Key_Return, Qt::ControlModifier);
    QCOMPARE(spy.count(), 1);
    QCOMPARE(spy.at(0).at(0).toString(), QString("/home/user/alpha.txt"));
}

void TestResultView::ctrlCPutsFileObjectMimeOnClipboard() {
    ResultView* view = NewPopulatedView();
    view->setCurrentIndex(view->model()->index(1, 0));
    QTest::keyClick(view, Qt::Key_C, Qt::ControlModifier);

    const QMimeData* mime = QApplication::clipboard()->mimeData();
    QVERIFY(mime->hasUrls());
    QCOMPARE(mime->urls().size(), 1);
    QCOMPARE(mime->urls().first(), QUrl::fromLocalFile("/home/user/docs/beta.txt"));
    QVERIFY(mime->hasFormat("x-special/gnome-copied-files"));
    QVERIFY(mime->data("x-special/gnome-copied-files").startsWith("copy\n"));
    QCOMPARE(mime->text(), QString("/home/user/docs/beta.txt"));  // plain-text fallback
}

void TestResultView::ctrlXPutsCutMarkerOnClipboard() {
    ResultView* view = NewPopulatedView();
    view->setCurrentIndex(view->model()->index(0, 0));
    QTest::keyClick(view, Qt::Key_X, Qt::ControlModifier);

    const QMimeData* mime = QApplication::clipboard()->mimeData();
    QVERIFY(mime->hasUrls());
    QVERIFY(mime->data("x-special/gnome-copied-files").startsWith("cut\n"));
}

void TestResultView::copyMimeCarriesAllSelectedUris() {
    ResultView* view = NewPopulatedView();
    view->selectionModel()->select(view->model()->index(0, 0),
                                   QItemSelectionModel::Select | QItemSelectionModel::Rows);
    view->selectionModel()->select(view->model()->index(2, 0),
                                   QItemSelectionModel::Select | QItemSelectionModel::Rows);
    QTest::keyClick(view, Qt::Key_C, Qt::ControlModifier);

    const QList<QUrl> urls = QApplication::clipboard()->mimeData()->urls();
    QCOMPARE(urls.size(), 2);
    QVERIFY(urls.contains(QUrl::fromLocalFile("/home/user/alpha.txt")));
    QVERIFY(urls.contains(QUrl::fromLocalFile("/gamma.txt")));
}

void TestResultView::contextCopyAndCutMatchKeyboard() {
    ResultView* view = NewPopulatedView();
    view->setCurrentIndex(view->model()->index(0, 0));
    QMenu* menu = view->BuildContextMenu(view);

    QAction* copy = menu->findChild<QAction*>("copyAction");
    QAction* cut = menu->findChild<QAction*>("cutAction");
    QVERIFY(copy != nullptr);
    QVERIFY(cut != nullptr);

    copy->trigger();
    QVERIFY(QApplication::clipboard()
                ->mimeData()
                ->data("x-special/gnome-copied-files")
                .startsWith("copy\n"));
    cut->trigger();
    QVERIFY(QApplication::clipboard()
                ->mimeData()
                ->data("x-special/gnome-copied-files")
                .startsWith("cut\n"));
    delete menu;
}

void TestResultView::deleteEmitsTrashRequested() {
    ResultView* view = NewPopulatedView();
    QSignalSpy trashSpy(view, &ResultView::TrashRequested);
    QSignalSpy permaSpy(view, &ResultView::DeletePermanentlyRequested);
    view->setCurrentIndex(view->model()->index(2, 0));
    QTest::keyClick(view, Qt::Key_Delete);
    QCOMPARE(trashSpy.count(), 1);
    QCOMPARE(permaSpy.count(), 0);
    QCOMPARE(trashSpy.at(0).at(0).toStringList(), QStringList{"/gamma.txt"});
}

void TestResultView::shiftDeleteEmitsDeletePermanentlyRequested() {
    ResultView* view = NewPopulatedView();
    QSignalSpy trashSpy(view, &ResultView::TrashRequested);
    QSignalSpy permaSpy(view, &ResultView::DeletePermanentlyRequested);
    view->setCurrentIndex(view->model()->index(1, 0));
    QTest::keyClick(view, Qt::Key_Delete, Qt::ShiftModifier);
    QCOMPARE(permaSpy.count(), 1);
    QCOMPARE(trashSpy.count(), 0);
    QCOMPARE(permaSpy.at(0).at(0).toStringList(), QStringList{"/home/user/docs/beta.txt"});
}

void TestResultView::contextMenuHasExpectedActions() {
    ResultView* view = NewPopulatedView();
    view->setCurrentIndex(view->model()->index(0, 0));
    QMenu* menu = view->BuildContextMenu(view);
    QVERIFY(menu->findChild<QAction*>("openAction") != nullptr);
    QVERIFY(menu->findChild<QAction*>("revealAction") != nullptr);
    QVERIFY(menu->findChild<QAction*>("copyAction") != nullptr);
    QVERIFY(menu->findChild<QAction*>("cutAction") != nullptr);
    QVERIFY(menu->findChild<QAction*>("copyPathAction") != nullptr);
    QVERIFY(menu->findChild<QAction*>("copyNameAction") != nullptr);
    QVERIFY(menu->findChild<QAction*>("openAction")->isEnabled());
    delete menu;
}

void TestResultView::contextMenuOpenDisabledForMultiSelection() {
    ResultView* view = NewPopulatedView();
    view->selectionModel()->select(view->model()->index(0, 0),
                                   QItemSelectionModel::Select | QItemSelectionModel::Rows);
    view->selectionModel()->select(view->model()->index(1, 0),
                                   QItemSelectionModel::Select | QItemSelectionModel::Rows);
    QMenu* menu = view->BuildContextMenu(view);
    QVERIFY(!menu->findChild<QAction*>("openAction")->isEnabled());
    delete menu;
}

void TestResultView::dragMimeDataIsFileObjectPayload() {
    ResultView* view = NewPopulatedView();
    QMimeData* mime = view->BuildDragMimeData({0, 2});
    QVERIFY(mime->hasUrls());
    const QList<QUrl> urls = mime->urls();
    QCOMPARE(urls.size(), 2);
    QCOMPARE(urls[0], QUrl::fromLocalFile("/home/user/alpha.txt"));
    QCOMPARE(urls[1], QUrl::fromLocalFile("/gamma.txt"));
    QCOMPARE(mime->text(), QString("/home/user/alpha.txt\n/gamma.txt"));
    // A drag is always a copy (docs/adr/0005): no gnome cut/copy marker.
    QVERIFY(!mime->hasFormat("x-special/gnome-copied-files"));
    delete mime;
}

void TestResultView::dragInitiationPreconditionsHold() {
    // Regression guard for the bug where drag-out never started: the payload
    // tests call BuildDragMimeData / startDrag directly, past the gate.
    // QAbstractItemView only calls startDrag when dragEnabled() is set AND
    // the rows carry Qt::ItemIsDragEnabled -- the model flags() override is
    // what supplies the latter (docs/adr/0013). Assert both on the real
    // view+model pairing, rather than simulating the mouse gesture, which
    // is unreliable on headless/older-Qt CI.
    ResultView* view = NewPopulatedView();
    QVERIFY(view->dragEnabled());
    const QModelIndex idx = view->model()->index(0, 0);
    QVERIFY(view->model()->flags(idx).testFlag(Qt::ItemIsDragEnabled));
}

void TestResultView::viewIsDragOnly() {
    ResultView* view = NewPopulatedView();
    QCOMPARE(view->dragDropMode(), QAbstractItemView::DragOnly);
    QVERIFY(view->dragEnabled());
}

void TestResultView::sizeHeaderFirstClickSortsDescending() {
    ResultView* view = NewPopulatedView();
    view->show();
    // The user's first click on the Size header section.
    QHeaderView* header = view->header();
    const int x = header->sectionViewportPosition(ResultModel::kSize) +
                  header->sectionSize(ResultModel::kSize) / 2;
    QTest::mouseClick(header->viewport(), Qt::LeftButton, {}, QPoint(x, header->height() / 2));
    QCOMPARE(view->header()->sortIndicatorSection(), static_cast<int>(ResultModel::kSize));
    QCOMPARE(view->header()->sortIndicatorOrder(), Qt::DescendingOrder);
    // Largest first after the descending sort.
    QCOMPARE(view->Model()->EntryAt(0).sizeBytes, 900u);
}

void TestResultView::restoreSelectionFollowsRowsByPathAcrossReset() {
    // Live monitoring re-runs the query, which is a full ResultModel reset;
    // SnapshotSelection + RestoreSelection keep the user on the same files
    // even when the new result set has them at different row indices.
    ResultView* view = NewPopulatedView();
    // setCurrentIndex first: on an ExtendedSelection view it replaces the
    // selection with the current row, so it has to precede the extension.
    view->setCurrentIndex(view->model()->index(2, 0));          // current == gamma.txt
    view->selectionModel()->select(view->model()->index(0, 0),  // alpha.txt
                                   QItemSelectionModel::Select | QItemSelectionModel::Rows);
    view->selectionModel()->select(view->model()->index(2, 0),  // gamma.txt
                                   QItemSelectionModel::Select | QItemSelectionModel::Rows);

    const ResultView::SelectionSnapshot snapshot = view->SnapshotSelection();
    QCOMPARE(snapshot.selectedPaths.size(), 2);

    // Same three files, reordered, plus a new one -- as a live refresh might
    // return after an unrelated file was created.
    view->Model()->SetEntries({
        MakeEntry("gamma.txt", "/", 50, 2'000'000'000ULL),
        MakeEntry("delta.txt", "/home/user", 10, 4'000'000'000ULL),
        MakeEntry("beta.txt", "/home/user/docs", 900, 1'000'000'000ULL),
        MakeEntry("alpha.txt", "/home/user", 100, 3'000'000'000ULL),
    });
    view->RestoreSelection(snapshot);

    const QStringList selected = view->SelectedFullPaths();
    QCOMPARE(selected.size(), 2);
    QVERIFY(selected.contains("/home/user/alpha.txt"));
    QVERIFY(selected.contains("/gamma.txt"));
    QCOMPARE(view->FullPathForRow(view->currentIndex().row()), QString("/gamma.txt"));
}

void TestResultView::restoreSelectionDropsRowsThatVanished() {
    // A selected file deleted out from under the user (trash, external rm)
    // simply drops from the selection -- no crash, no stale row.
    ResultView* view = NewPopulatedView();
    view->setCurrentIndex(view->model()->index(1, 0));          // current == beta.txt
    view->selectionModel()->select(view->model()->index(0, 0),  // alpha.txt
                                   QItemSelectionModel::Select | QItemSelectionModel::Rows);
    view->selectionModel()->select(view->model()->index(1, 0),  // beta.txt
                                   QItemSelectionModel::Select | QItemSelectionModel::Rows);

    const ResultView::SelectionSnapshot snapshot = view->SnapshotSelection();
    QCOMPARE(snapshot.selectedPaths.size(), 2);

    view->Model()->SetEntries({
        MakeEntry("alpha.txt", "/home/user", 100, 3'000'000'000ULL),
        MakeEntry("gamma.txt", "/", 50, 2'000'000'000ULL),
    });
    view->RestoreSelection(snapshot);

    const QStringList selected = view->SelectedFullPaths();
    QCOMPARE(selected.size(), 1);
    QVERIFY(selected.contains("/home/user/alpha.txt"));
    QVERIFY(!selected.contains("/home/user/docs/beta.txt"));
}

void TestResultView::restoreSelectionReinstatesKeyboardFocus() {
    ResultView* view = NewPopulatedView();
    view->show();
    QVERIFY(QTest::qWaitForWindowExposed(view));
    view->setFocus();
    QVERIFY(view->hasFocus());
    view->setCurrentIndex(view->model()->index(1, 0));

    const ResultView::SelectionSnapshot snapshot = view->SnapshotSelection();
    QVERIFY(snapshot.hadFocus);

    view->Model()->SetEntries(ThreeEntries());
    view->RestoreSelection(snapshot);
    QVERIFY(view->hasFocus());
}

// H2: a live refresh that returns what is already on screen -- in engine
// order, as a re-run query does, under an active Size sort -- leaves the
// view alone: no reset, same selection, current row and scroll position.
void TestResultView::liveRefreshWithSameRowsDoesNothing() {
    const std::vector<DisplayEntry> entries = ManyEntries(200);
    ResultView* view = NewShownView(entries);
    QVERIFY(QTest::qWaitForWindowExposed(view));
    view->sortByColumn(ResultModel::kSize, Qt::DescendingOrder);
    view->setCurrentIndex(view->model()->index(85, 0));
    view->selectionModel()->select(view->model()->index(90, 0),
                                   QItemSelectionModel::Select | QItemSelectionModel::Rows);
    view->scrollTo(view->model()->index(80, 0), QAbstractItemView::PositionAtTop);
    const QStringList selected = view->SelectedFullPaths();
    const int currentRow = view->currentIndex().row();
    const int scroll = view->verticalScrollBar()->value();
    QVERIFY(scroll > 0);

    std::vector<DisplayEntry> refreshed(entries.rbegin(), entries.rend());
    for (size_t i = 0; i < refreshed.size(); ++i) {
        refreshed[i].sourceIndex = i;  // differs per search; not part of the comparison
    }
    QSignalSpy resetSpy(view->model(), &QAbstractItemModel::modelReset);
    const bool changed = view->ApplyResults(refreshed, true);
    QCoreApplication::processEvents();

    QCOMPARE(resetSpy.count(), 0);
    QVERIFY(!changed);
    QCOMPARE(view->SelectedFullPaths(), selected);
    QCOMPARE(view->currentIndex().row(), currentRow);
    QCOMPARE(view->verticalScrollBar()->value(), scroll);
}

// H3: a live refresh that does change the rows, under a Size sort. The rows
// arrive in engine order and must be shown in size order under the same
// arrow, after one reset, with the selection back and the file that was at
// the top of the viewport still there -- though thirty new, larger files now
// sort above it.
void TestResultView::liveRefreshWithChangedRowsKeepsSortSelectionAndTopRow() {
    const std::vector<DisplayEntry> entries = ManyEntries(200);
    ResultView* view = NewShownView(entries);
    QVERIFY(QTest::qWaitForWindowExposed(view));
    view->sortByColumn(ResultModel::kSize, Qt::DescendingOrder);
    view->setCurrentIndex(view->model()->index(85, 0));
    view->selectionModel()->select(view->model()->index(90, 0),
                                   QItemSelectionModel::Select | QItemSelectionModel::Rows);
    view->scrollTo(view->model()->index(80, 0), QAbstractItemView::PositionAtTop);
    const QStringList selected = Sorted(view->SelectedFullPaths());
    QCOMPARE(selected.size(), 2);
    const QString currentPath = view->FullPathForRow(view->currentIndex().row());
    const int topRow = view->indexAt(QPoint(1, 1)).row();
    const QString topPath = TopVisiblePath(*view);
    QVERIFY(topRow > 0);

    // The old rows minus one of the smallest (far below the viewport), then
    // thirty new files bigger than any of them.
    std::vector<DisplayEntry> refreshed(entries.begin() + 1, entries.end());
    for (int i = 0; i < 30; ++i) {
        refreshed.push_back(MakeEntry("new" + std::to_string(100 + i) + ".bin", "/data/new", 5000,
                                      static_cast<uint64_t>(i)));
    }
    QSignalSpy resetSpy(view->model(), &QAbstractItemModel::modelReset);
    QVERIFY(view->ApplyResults(refreshed, true));
    QCoreApplication::processEvents();

    QCOMPARE(resetSpy.count(), 1);
    QCOMPARE(view->header()->sortIndicatorSection(), static_cast<int>(ResultModel::kSize));
    QCOMPARE(view->header()->sortIndicatorOrder(), Qt::DescendingOrder);
    QCOMPARE(view->Model()->rowCount(), 229);
    QVERIFY(IsSortedBySizeDescending(*view->Model()));
    QCOMPARE(Sorted(view->SelectedFullPaths()), selected);
    QCOMPARE(view->FullPathForRow(view->currentIndex().row()), currentPath);
    QCOMPARE(TopVisiblePath(*view), topPath);
    QCOMPARE(view->indexAt(QPoint(1, 1)).row(), topRow + 30);
}

// R9 (review D2): restoring the selection costs one selection change, not
// one per row (which was quadratic: seconds at 10,000 selected rows).
void TestResultView::liveRefreshRestoresALargeSelectionQuickly() {
    const std::vector<DisplayEntry> entries = ManyEntries(10000);
    ResultView* view = NewShownView(entries);
    QVERIFY(QTest::qWaitForWindowExposed(view));
    view->selectAll();
    QCOMPARE(view->SelectedFullPaths().size(), 10000);

    std::vector<DisplayEntry> refreshed(entries.begin() + 1, entries.end());
    QElapsedTimer timer;
    timer.start();
    QVERIFY(view->ApplyResults(refreshed, true));
    const qint64 elapsedMs = timer.elapsed();

    QCOMPARE(view->SelectedFullPaths().size(), 9999);
    QVERIFY2(elapsedMs < 1000, qPrintable(QString("took %1 ms").arg(elapsedMs)));
}

// R10 (review P6): a view scrolled to the very top stays there, so rows a
// live refresh adds above the old first row are seen instead of hidden.
void TestResultView::liveRefreshAtTheTopStaysAtTheTopAndShowsNewRows() {
    const std::vector<DisplayEntry> entries = ManyEntries(200);
    ResultView* view = NewShownView(entries);
    QVERIFY(QTest::qWaitForWindowExposed(view));
    view->sortByColumn(ResultModel::kSize, Qt::DescendingOrder);
    view->scrollToTop();
    QCOMPARE(view->verticalScrollBar()->value(), 0);

    std::vector<DisplayEntry> refreshed = entries;
    refreshed.push_back(MakeEntry("biggest.bin", "/data/new", 999999, 1));
    QVERIFY(view->ApplyResults(refreshed, true));
    QCoreApplication::processEvents();

    QCOMPARE(view->verticalScrollBar()->value(), 0);
    QCOMPARE(TopVisiblePath(*view), QString("/data/new/biggest.bin"));
}

// H4: when the file at the top of the viewport is gone after a live
// refresh, the view keeps its vertical scroll value instead of jumping to
// the top -- clamped when the list became too short for it.
void TestResultView::liveRefreshWhoseTopFileVanishedKeepsScrollValue() {
    const std::vector<DisplayEntry> entries = ManyEntries(200);
    ResultView* view = NewShownView(entries);
    QVERIFY(QTest::qWaitForWindowExposed(view));
    view->scrollTo(view->model()->index(60, 0), QAbstractItemView::PositionAtTop);
    QCOMPARE(view->indexAt(QPoint(1, 1)).row(), 60);
    const int scroll = view->verticalScrollBar()->value();
    QVERIFY(scroll > 0);

    std::vector<DisplayEntry> refreshed = entries;
    refreshed.erase(refreshed.begin() + 60);
    QVERIFY(view->ApplyResults(refreshed, true));
    QCoreApplication::processEvents();
    QCOMPARE(view->verticalScrollBar()->value(), scroll);

    const std::vector<DisplayEntry> shorter(entries.begin(), entries.begin() + 40);
    QVERIFY(view->ApplyResults(shorter, true));
    QCoreApplication::processEvents();
    const QScrollBar* bar = view->verticalScrollBar();
    QVERIFY(bar->maximum() > 0);
    QVERIFY(bar->maximum() < scroll);
    QCOMPARE(bar->value(), bar->maximum());
}

// H5: a new search while a Size sort is active shows its rows already
// sorted, after a single model reset (SetEntries then sort() would be two).
void TestResultView::newSearchUnderASortIsSortedAfterOneReset() {
    ResultView* view = NewPopulatedView();
    view->sortByColumn(ResultModel::kSize, Qt::DescendingOrder);
    QSignalSpy resetSpy(view->model(), &QAbstractItemModel::modelReset);

    std::vector<DisplayEntry> engineOrder{
        MakeEntry("one.txt", "/x", 10, 1),
        MakeEntry("three.txt", "/x", 300, 3),
        MakeEntry("two.txt", "/x", 20, 2),
    };
    QVERIFY(view->ApplyResults(std::move(engineOrder), false));

    QCOMPARE(resetSpy.count(), 1);
    QCOMPARE(view->Model()->rowCount(), 3);
    QCOMPARE(view->Model()->EntryAt(0).sizeBytes, 300u);
    QCOMPARE(view->Model()->EntryAt(1).sizeBytes, 20u);
    QCOMPARE(view->Model()->EntryAt(2).sizeBytes, 10u);
}

// H6: a new search is a fresh start: nothing left selected and the view back
// at the top.
void TestResultView::newSearchClearsSelectionAndStartsAtTop() {
    ResultView* view = NewShownView(ManyEntries(200));
    QVERIFY(QTest::qWaitForWindowExposed(view));
    view->setCurrentIndex(view->model()->index(70, 0));
    view->scrollTo(view->model()->index(60, 0), QAbstractItemView::PositionAtTop);
    QVERIFY(!view->SelectedFullPaths().isEmpty());
    QVERIFY(view->verticalScrollBar()->value() > 0);

    QVERIFY(view->ApplyResults(ManyEntries(150), false));
    QCoreApplication::processEvents();

    QVERIFY(view->SelectedFullPaths().isEmpty());
    QVERIFY(!view->currentIndex().isValid());
    QCOMPARE(view->verticalScrollBar()->value(), 0);
}

// I1: double-clicking a row opens that file.
void TestResultView::doubleClickOnARowEmitsOpenRequested() {
    ResultView* view = NewPopulatedView();
    view->show();
    QVERIFY(QTest::qWaitForWindowExposed(view));
    QSignalSpy spy(view, &ResultView::OpenRequested);

    DoubleClick(view->viewport(), view->visualRect(view->model()->index(1, 0)).center());

    QCOMPARE(spy.count(), 1);
    QCOMPARE(spy.at(0).at(0).toString(), QString("/home/user/docs/beta.txt"));
}

// I2: double-clicking the empty area below the last row opens nothing.
void TestResultView::doubleClickBelowTheLastRowEmitsNothing() {
    ResultView* view = NewPopulatedView();
    view->show();
    QVERIFY(QTest::qWaitForWindowExposed(view));
    const QPoint below(10, view->viewport()->height() - 5);
    QVERIFY(!view->indexAt(below).isValid());
    QSignalSpy spy(view, &ResultView::OpenRequested);

    DoubleClick(view->viewport(), below);

    QCOMPARE(spy.count(), 0);
}

// I3: a single click only selects, even when the desktop asks for
// single-click activation (KDE's setting): opening listens to doubleClicked,
// not activated, which that setting fires on one click.
void TestResultView::singleClickSelectsWithoutOpening() {
    SingleClickActivationStyle style;  // declared first so it outlives the view
    ResultModel model;
    model.SetEntries(ThreeEntries());
    ResultView view;
    view.setStyle(&style);
    view.resize(800, 400);
    view.SetResultModel(&model);
    view.show();
    QVERIFY(QTest::qWaitForWindowExposed(&view));
    QSignalSpy spy(&view, &ResultView::OpenRequested);

    const QRect rect = view.visualRect(model.index(1, 0));
    QTest::mouseClick(view.viewport(), Qt::LeftButton, Qt::NoModifier, rect.center());

    QCOMPARE(view.SelectedFullPaths(), QStringList{"/home/user/docs/beta.txt"});
    QCOMPARE(spy.count(), 0);
}

// "caf\xE9.txt" isn't UTF-8. Turning it into text would name another file.
void TestResultView::actionsUseTheExactNameWhenItIsNotText() {
    ResultModel model;
    model.SetEntries({MakeEntry("caf\xE9 1.txt", "/a", 1, 1)});
    ResultView view;
    view.SetResultModel(&model);
    view.setCurrentIndex(model.index(0, 0));

    QCOMPARE(PathFromQString(view.FullPathForRow(0)), std::string("/a/caf\xE9 1.txt"));
    QTest::keyClick(&view, Qt::Key_X, Qt::ControlModifier);
    const QMimeData* mime = QApplication::clipboard()->mimeData();
    QCOMPARE(mime->data("x-special/gnome-copied-files"),
             QByteArray("cut\nfile:///a/caf%E9%201.txt"));
    QCOMPARE(mime->urls().at(0).toEncoded(), QByteArray("file:///a/caf%E9%201.txt"));
}

void TestResultView::rowsShowHiddenCharacters() {
    ResultModel model;
    model.SetEntries({MakeEntry("invoice\u202Efdp.exe", "/a\nb", 1, 1)});
    QCOMPARE(model.data(model.index(0, ResultModel::kName)).toString(),
             QString("invoice[U+202E]fdp.exe"));
    QCOMPARE(model.data(model.index(0, ResultModel::kPath)).toString(),
             QStringLiteral("/a\u2424b"));
}

QTEST_MAIN(TestResultView)
#include "test_ResultView.moc"
