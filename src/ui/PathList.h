#pragma once

#include <QListWidget>

#include <string>
#include <vector>

namespace indexed {

// A list widget of folders, as Settings and the first-run dialog use. What is
// shown can differ from the path (DisplayPath), so each item carries both.
void AddPathItem(QListWidget* list, const std::string& path);
std::string PathOfItem(const QListWidgetItem* item);
std::vector<std::string> PathsInList(const QListWidget* list);

}  // namespace indexed
