//
//          Copyright (c) 2026, Gittyup contributors
//
// This software is licensed under the MIT License. The LICENSE.md file
// describes the conditions under which this software may be distributed.
//

#ifndef CHANGEDFILESMODEL_H
#define CHANGEDFILESMODEL_H

#include "git/Diff.h"
#include <QAbstractListModel>
#include <QSet>

// The files of a diff as a flat list or a tree with collapsible directories.
// For the uncommitted changes, the staged and the unstaged files are listed
// by separate models.
class ChangedFilesModel : public QAbstractListModel {
  Q_OBJECT

  Q_PROPERTY(int fileCount READ fileCount NOTIFY fileCountChanged)
  Q_PROPERTY(int selectedCount READ selectedCount NOTIFY selectionChanged)

public:
  enum Filter { All, Staged, Unstaged };

  enum Role {
    PathRole = Qt::UserRole,
    NameRole,
    DirRole,
    StatusRole,
    StageStateRole,
    DepthRole,
    IsDirRole,
    ExpandedRole,
    SelectedRole
  };

  ChangedFilesModel(Filter filter, QObject *parent = nullptr);

  void setDiff(const git::Diff &diff);
  void setListMode(bool list);
  void setHideUntracked(bool hide);

  // Reload the stage state of the files.
  void refresh();

  int fileCount() const { return mFileCount; }

  QString path(int row) const;
  bool isDir(int row) const;
  // The files at or below the row.
  QStringList files(int row) const;
  QStringList allFiles() const;
  int rowOf(const QString &path) const;

  void toggle(int row);

  // The files that are selected to act on them together. A directory is
  // selected when all of its files are.
  int selectedCount() const { return mSelected.size(); }
  bool isSelected(int row) const;
  QStringList selectedFiles() const;
  // Select the files at or below the row too, or no longer if they are.
  void toggleSelection(int row);
  // Select the files from the row that was toggled last to this one, and keep
  // the ones that are selected if 'add'.
  void extendSelection(int row, bool add);
  void clearSelection();

  int rowCount(const QModelIndex &parent = QModelIndex()) const override;
  QVariant data(const QModelIndex &index,
                int role = Qt::DisplayRole) const override;
  QHash<int, QByteArray> roleNames() const override;

signals:
  void fileCountChanged();
  void selectionChanged();

private:
  struct Item {
    QString path;
    QString name;
    QString dir;
    QChar status;
    int state = 0;
    int depth = 0;
    bool isDir = false;
  };

  void rebuild();
  bool accepts(int index) const;
  void updateSelection();

  Filter mFilter;
  git::Diff mDiff;
  bool mList = true;
  bool mHideUntracked = false;
  QSet<QString> mCollapsed;
  QList<Item> mItems;
  int mFileCount = 0;

  // All listed files, also the ones in collapsed directories.
  QStringList mPaths;
  QSet<QString> mSelected;
  // The directories with files that aren't selected.
  QSet<QString> mUnselectedDirs;
  // The path of the row that was toggled last.
  QString mAnchor;
};

#endif
