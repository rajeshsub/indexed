#pragma once

#include <QAbstractTableModel>

#include "ui/DisplayEntry.h"
#include <string>
#include <unordered_set>
#include <vector>

namespace indexed {

// QAbstractTableModel over a DisplayEntry snapshot (indexed-plan.md §6.1,
// §19). ResultView owns column widths/header behavior; this class only owns
// the data + sorting/mapping logic. A fresh snapshot is loaded wholesale via
// SetEntries -- there's no incremental update path. ResultView::ApplyResults
// decides when that happens: it pre-sorts new results with SortEntries so a
// search costs one reset, and skips a live refresh whose rows are unchanged
// (HasSameRows) so it costs none.
class ResultModel : public QAbstractTableModel {
    Q_OBJECT

public:
    enum Column {
        kName = 0,
        kPath = 1,
        kSize = 2,
        kDateModified = 3,
        kColumnCount = 4,
    };

    explicit ResultModel(QObject* parent = nullptr);

    int rowCount(const QModelIndex& parent = QModelIndex()) const override;
    int columnCount(const QModelIndex& parent = QModelIndex()) const override;
    QVariant data(const QModelIndex& index, int role = Qt::DisplayRole) const override;
    QVariant headerData(int section, Qt::Orientation orientation,
                        int role = Qt::DisplayRole) const override;
    Qt::ItemFlags flags(const QModelIndex& index) const override;

    // Sorts the internal snapshot in place with SortEntries.
    //
    // Implemented as one full beginResetModel()/endResetModel() per call,
    // not the layoutAboutToBeChanged/changePersistentIndex/layoutChanged
    // dance that would preserve selection: only QTreeView's own sorting calls
    // it (a header click, or sortByColumn), where re-ordering the whole list
    // is what was asked for. Search results never come through here --
    // ResultView::ApplyResults sorts them with SortEntries before its single
    // SetEntries reset and restores the user's place itself on a live
    // refresh -- so the simpler reset stays easy to reason about.
    void sort(int column, Qt::SortOrder order = Qt::AscendingOrder) override;

    // Sorts `entries` in place by `column`, in `order`. Size/Date sort
    // numerically on DisplayEntry::sizeBytes/lastModifiedNs (not the
    // formatted text, which would sort "10 B" before "9 B" lexically).
    // Name/Path sort case-insensitively -- a reasonable default for a
    // file-search tool where case-only differences are rare and users expect
    // "a" and "A" to interleave, not cluster.
    //
    // A total order: rows equal on the column's key are ordered by full path
    // (parentDir, then name, bytewise ascending) whatever `order` is, so
    // sorting the same rows again -- e.g. a live refresh re-running the
    // query -- gives the identical order instead of reshuffling equal sizes
    // (std::sort alone is unstable). An unknown column leaves `entries` as is.
    static void SortEntries(std::vector<DisplayEntry>& entries, int column, Qt::SortOrder order);

    // True if `entries` has the same rows in the same order as the current
    // snapshot, comparing name, parentDir, sizeBytes and lastModifiedNs. The
    // display text is derived from those, and sourceIndex is ignored: it is
    // a position in the SearchResult vector of whichever search built the
    // row, not something the user sees.
    bool HasSameRows(const std::vector<DisplayEntry>& entries) const;

    // Replaces the whole snapshot, e.g. when a new search completes.
    void SetEntries(std::vector<DisplayEntry> entries);

    // Maps a row back to the DisplayEntry it displays, e.g. for
    // ResultView/MainWindow action handling (open/reveal/copy/etc.).
    const DisplayEntry& EntryAt(int row) const;

    // Full path of the file shown at `row` (parentDir + "/" + name).
    std::string FullPath(int row) const;

    // Rows whose file is being moved to Trash or deleted in the background
    // (docs/adr/0014) are shown greyed out until the operation finishes.
    // Survives SetEntries, so a refresh mid-operation keeps them marked.
    void SetPendingPaths(std::unordered_set<std::string> paths);
    bool IsPending(int row) const;

private:
    std::vector<DisplayEntry> entries_;
    std::unordered_set<std::string> pendingPaths_;
};

}  // namespace indexed
