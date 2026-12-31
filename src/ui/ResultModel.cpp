#include "ui/ResultModel.h"

#include <QColor>

#include "ui/PathText.h"
#include <algorithm>
#include <cctype>
#include <cstdint>

namespace indexed {

namespace {

// Case-insensitive lexical three-way comparison for Name/Path columns
// (negative, zero or positive, like strcmp). Bytewise tolower is sufficient
// here: DisplayEntry::name/parentDir come from filesystem paths, which are
// treated as opaque byte strings elsewhere in this codebase (see IndexPool),
// so a locale-aware collation isn't warranted -- and would make sort order
// depend on the runtime locale.
int CompareCaseInsensitive(const std::string& a, const std::string& b) {
    const size_t n = std::min(a.size(), b.size());
    for (size_t i = 0; i < n; ++i) {
        const unsigned char ca = static_cast<unsigned char>(std::tolower(a[i]));
        const unsigned char cb = static_cast<unsigned char>(std::tolower(b[i]));
        if (ca != cb) {
            return ca < cb ? -1 : 1;
        }
    }
    if (a.size() == b.size()) {
        return 0;
    }
    return a.size() < b.size() ? -1 : 1;
}

int CompareNumbers(uint64_t a, uint64_t b) {
    if (a == b) {
        return 0;
    }
    return a < b ? -1 : 1;
}

// Three-way comparison of two rows on `column`'s sort key.
int CompareOnColumn(const DisplayEntry& a, const DisplayEntry& b, int column) {
    switch (column) {
        case ResultModel::kName:
            return CompareCaseInsensitive(a.name, b.name);
        case ResultModel::kPath:
            return CompareCaseInsensitive(a.parentDir, b.parentDir);
        case ResultModel::kSize:
            return CompareNumbers(a.sizeBytes, b.sizeBytes);
        case ResultModel::kDateModified:
            return CompareNumbers(a.lastModifiedNs, b.lastModifiedNs);
        default:
            return 0;
    }
}

// The tie-break that makes every sort a total order: full path, as
// parentDir then name, bytewise (std::string compares as unsigned char).
bool FullPathLess(const DisplayEntry& a, const DisplayEntry& b) {
    if (a.parentDir != b.parentDir) {
        return a.parentDir < b.parentDir;
    }
    return a.name < b.name;
}

bool SameRow(const DisplayEntry& a, const DisplayEntry& b) {
    return a.sizeBytes == b.sizeBytes && a.lastModifiedNs == b.lastModifiedNs && a.name == b.name &&
           a.parentDir == b.parentDir;
}

}  // namespace

ResultModel::ResultModel(QObject* parent) : QAbstractTableModel(parent) {}

int ResultModel::rowCount(const QModelIndex& parent) const {
    if (parent.isValid()) {
        return 0;
    }
    return static_cast<int>(entries_.size());
}

int ResultModel::columnCount(const QModelIndex& parent) const {
    if (parent.isValid()) {
        return 0;
    }
    return kColumnCount;
}

QVariant ResultModel::data(const QModelIndex& index, int role) const {
    if (!index.isValid() || index.row() < 0 ||
        static_cast<size_t>(index.row()) >= entries_.size()) {
        return QVariant();
    }

    const DisplayEntry& entry = entries_[static_cast<size_t>(index.row())];

    if (role == Qt::DisplayRole) {
        switch (index.column()) {
            case kName:
                return DisplayPath(entry.name);
            case kPath:
                return DisplayPath(entry.parentDir);
            case kSize:
                return QString::fromStdString(entry.sizeText);
            case kDateModified:
                return QString::fromStdString(entry.dateText);
            default:
                return QVariant();
        }
    }

    if (IsPending(index.row())) {
        if (role == Qt::ForegroundRole) {
            return QColor(Qt::gray);
        }
        if (role == Qt::ToolTipRole) {
            return QStringLiteral("Being moved to Trash or deleted…");
        }
    }

    if (role == Qt::TextAlignmentRole && index.column() == kSize) {
        return QVariant(static_cast<int>(Qt::AlignRight | Qt::AlignVCenter));
    }

    return QVariant();
}

Qt::ItemFlags ResultModel::flags(const QModelIndex& index) const {
    if (!index.isValid()) {
        return Qt::NoItemFlags;
    }
    // Rows are selectable and draggable (drag a result out to a file
    // manager); nothing in this view is editable in place. ItemIsDragEnabled
    // is what makes QAbstractItemView actually initiate a drag -- without it
    // ResultView::startDrag is never reached.
    return Qt::ItemIsSelectable | Qt::ItemIsEnabled | Qt::ItemIsDragEnabled;
}

QVariant ResultModel::headerData(int section, Qt::Orientation orientation, int role) const {
    if (orientation != Qt::Horizontal || role != Qt::DisplayRole) {
        return QAbstractTableModel::headerData(section, orientation, role);
    }

    switch (section) {
        case kName:
            return QStringLiteral("Name");
        case kPath:
            return QStringLiteral("Path");
        case kSize:
            return QStringLiteral("Size");
        case kDateModified:
            return QStringLiteral("Date Modified");
        default:
            return QVariant();
    }
}

void ResultModel::sort(int column, Qt::SortOrder order) {
    beginResetModel();
    SortEntries(entries_, column, order);
    endResetModel();
}

void ResultModel::SortEntries(std::vector<DisplayEntry>& entries, int column, Qt::SortOrder order) {
    if (column < 0 || column >= kColumnCount) {
        return;
    }
    const bool ascending = (order == Qt::AscendingOrder);
    std::sort(entries.begin(), entries.end(),
              [column, ascending](const DisplayEntry& a, const DisplayEntry& b) {
                  const int byKey = CompareOnColumn(a, b, column);
                  if (byKey != 0) {
                      return ascending ? byKey < 0 : byKey > 0;
                  }
                  return FullPathLess(a, b);
              });
}

bool ResultModel::HasSameRows(const std::vector<DisplayEntry>& entries) const {
    return std::equal(entries_.begin(), entries_.end(), entries.begin(), entries.end(), SameRow);
}

void ResultModel::SetEntries(std::vector<DisplayEntry> entries) {
    beginResetModel();
    entries_ = std::move(entries);
    endResetModel();
}

const DisplayEntry& ResultModel::EntryAt(int row) const {
    return entries_.at(static_cast<size_t>(row));
}

std::string ResultModel::FullPath(int row) const {
    const DisplayEntry& entry = EntryAt(row);
    return entry.parentDir == "/" ? "/" + entry.name : entry.parentDir + "/" + entry.name;
}

void ResultModel::SetPendingPaths(std::unordered_set<std::string> paths) {
    pendingPaths_ = std::move(paths);
    if (!entries_.empty()) {
        emit dataChanged(index(0, 0), index(rowCount() - 1, kColumnCount - 1),
                         {Qt::ForegroundRole, Qt::ToolTipRole});
    }
}

bool ResultModel::IsPending(int row) const {
    return !pendingPaths_.empty() && pendingPaths_.count(FullPath(row)) != 0;
}

}  // namespace indexed
