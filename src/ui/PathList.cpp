#include "ui/PathList.h"

#include "ui/PathText.h"

namespace indexed {

void AddPathItem(QListWidget* list, const std::string& path) {
    auto* item = new QListWidgetItem(DisplayPath(path), list);
    item->setData(Qt::UserRole, PathToQString(path));
}

std::string PathOfItem(const QListWidgetItem* item) {
    return PathFromQString(item->data(Qt::UserRole).toString());
}

std::vector<std::string> PathsInList(const QListWidget* list) {
    std::vector<std::string> paths;
    paths.reserve(static_cast<size_t>(list->count()));
    for (int i = 0; i < list->count(); ++i) {
        paths.push_back(PathOfItem(list->item(i)));
    }
    return paths;
}

}  // namespace indexed
