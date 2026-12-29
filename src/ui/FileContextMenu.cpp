//
//          Copyright (c) 2016, Scientific Toolworks, Inc.
//
// This software is licensed under the MIT License. The LICENSE.md file
// describes the conditions under which this software may be distributed.
//
// Author: Jason Haslam
//

#include "FileContextMenu.h"
#include "dialogs/ConfirmDialog.h"
#include "RepoView.h"
#include "IgnoreDialog.h"
#include "conf/Settings.h"
#include "Debug.h"
#include "dialogs/SettingsDialog.h"
#include "git/Diff.h"
#include "git/Index.h"
#include "git/Tree.h"
#include "host/Repository.h"
#include "tools/EditTool.h"
#include "tools/ShowTool.h"
#include <QApplication>
#include <QClipboard>
#include <QDir>
#include <QPushButton>
#include <QFileDialog>
#include <QDesktopServices>
#include <QFileInfo>
#include <QSet>
#include <qfileinfo.h>

namespace {

void warnRevisionNotFound(QWidget *parent, const QString &fragment,
                          const QString &file) {
  QString title = FileContextMenu::tr("Revision Not Found");
  QString text =
      FileContextMenu::tr("The selected file doesn't have a %1 revision.")
          .arg(fragment);
  ConfirmDialog::warning(parent, title, text, file);
}

void handlePath(const git::Repository &repo, const QString &path,
                const git::Diff &diff, QStringList &modified,
                QStringList &untracked) {
  auto fullPath = repo.workdir().absoluteFilePath(path);
  Debug("FileContextMenu handlePath()" << path);

  if (QFileInfo(fullPath).isDir()) {
    auto dir = QDir(path);

    for (auto entry : QDir(fullPath).entryList(
             QDir::NoDotAndDotDot | QDir::Hidden | QDir::Dirs | QDir::Files)) {
      handlePath(repo, dir.filePath(entry), diff, modified, untracked);
    }

  } else {
    int index = diff.indexOf(path);
    if (index < 0)
      return;

    switch (diff.status(index)) {
      case GIT_DELTA_DELETED:
      case GIT_DELTA_MODIFIED:
        modified.append(path);
        break;

      case GIT_DELTA_UNTRACKED:
        untracked.append(path);
        break;

      case GIT_DELTA_UNMODIFIED: // fall through
      case GIT_DELTA_ADDED:      // fall through
      case GIT_DELTA_RENAMED:    // fall through
      case GIT_DELTA_COPIED:     // fall through
      case GIT_DELTA_IGNORED:    // fall through
      case GIT_DELTA_TYPECHANGE: // fall through
      case GIT_DELTA_UNREADABLE: // fall through
      case GIT_DELTA_CONFLICTED: // fall through
        break;
    }
  }
}

// The changed files of the status among 'files' and in the folders among them.
QStringList changedFiles(const git::Diff &diff, const QStringList &files) {
  QStringList result;
  if (!diff.isStatusDiff())
    return result;

  QSet<QString> names(files.begin(), files.end());
  for (int i = 0; i < diff.count(); ++i) {
    QString name = diff.name(i);
    bool chosen = names.contains(name);
    int slash = name.lastIndexOf('/');
    while (!chosen && slash > 0) {
      chosen = names.contains(name.left(slash));
      slash = name.lastIndexOf('/', slash - 1);
    }

    if (chosen)
      result.append(name);
  }

  return result;
}

// The ones of the changed files that can be stashed.
QStringList stashableFiles(const git::Repository &repo, const git::Diff &diff,
                           const QStringList &changed) {
  // git can't stash anything as long as there are conflicts.
  QStringList result;
  if (diff.isConflicted())
    return result;

  // Submodules and other repositories stay.
  QDir dir = repo.workdir();
  for (const QString &name : changed) {
    QFileInfo info(dir.filePath(name));
    if (info.isSymLink() || !info.isDir())
      result.append(name);
  }

  return result;
}

} // namespace

FileContextMenu::FileContextMenu(RepoView *view, const QStringList &files,
                                 const git::Index &index, QWidget *parent)
    : QMenu(parent), mView(view), mFiles(files) {
  // Show diff and merge tools for the currently selected diff.
  git::Diff diff = view->diff();
  git::Repository repo = view->repo();

  if (!diff.isValid())
    return;

  // Create external tools.
  QList<ExternalTool *> showTools;
  QList<ExternalTool *> editTools;
  QList<ExternalTool *> diffTools;
  QList<ExternalTool *> diffToLocalTools;
  QList<ExternalTool *> mergeTools;

  // The tools are for a single file. The ones of the first file are shown
  // disabled for several files.
  for (const QString &file : files.mid(0, 1)) {
    // Convert to absolute path.
    QString path = repo.workdir().filePath(file);

    // Add show tool.
    showTools.append(new ShowTool(path, this));

    // Add edit tool.
    editTools.append(new EditTool(path, this));

    ExternalTool *tool = nullptr;
    // Add diff to local
    if ((tool = ExternalTool::create(file, diff, repo, true, this))) {
      Q_ASSERT(tool->kind() == ExternalTool::Diff);
      diffToLocalTools.append(tool);
      connect(tool, &ExternalTool::error, [this](ExternalTool::Error error) {
        if (error != ExternalTool::BashNotFound)
          return;

        ConfirmDialog::warning(
            this, tr("Bash Not Found"), tr("Bash was not found on your PATH."),
            tr("Bash is required to execute external tools."));
      });
    }

    // Add diff or merge tool.
    if ((tool = ExternalTool::create(file, diff, repo, false, this))) {
      switch (tool->kind()) {
        case ExternalTool::Diff:
          diffTools.append(tool);
          break;

        case ExternalTool::Merge:
          mergeTools.append(tool);
          break;

        case ExternalTool::Show: // fall through
        case ExternalTool::Edit:
          Q_ASSERT(false);
          break;
      }

      connect(tool, &ExternalTool::error, [this](ExternalTool::Error error) {
        if (error != ExternalTool::BashNotFound)
          return;

        ConfirmDialog::warning(
            this, tr("Bash Not Found"), tr("Bash was not found on your PATH."),
            tr("Bash is required to execute external tools."));
      });
    }
  }

  // Add external tool actions.
  addExternalToolsAction(showTools);
  addExternalToolsAction(editTools);
  addExternalToolsAction(diffTools);
  mDoubleClickAction = addExternalToolsAction(diffToLocalTools);
  addExternalToolsAction(mergeTools);

  if (!isEmpty())
    addSeparator();

  QList<git::Commit> commits = view->commits();
  if (commits.isEmpty()) {
    handleUncommittedChanges(index, files);
  } else {
    handleCommits(commits, files);
  }

  // TODO: moving this into handleWorkingDirChanges()? Because
  // Locking committed files does not make sense or?
  // LFS
  if (repo.lfsIsInitialized()) {
    addSeparator();

    bool locked = false;
    for (const QString &file : files) {
      if (repo.lfsIsLocked(file)) {
        locked = true;
        break;
      }
    }

    addAction(locked ? tr("Unlock") : tr("Lock"),
              [view, files, locked] { view->lfsSetLocked(files, !locked); });
  }

  // Add single selection actions. They are disabled for several files.
  if (!files.isEmpty()) {
    bool single = (files.size() == 1);
    addSeparator();

    // Copy File Name
    QDir dir = repo.workdir();
    QString file = files.first();
    QString rel = QDir::toNativeSeparators(file);
    QString abs = QDir::toNativeSeparators(dir.filePath(file));
    QString name = QFileInfo(file).fileName();
    QMenu *copy = addMenu(tr("Copy File Name"));
    copy->menuAction()->setEnabled(single);
    if (!name.isEmpty() && name != file) {
      copy->addAction(name,
                      [name] { QApplication::clipboard()->setText(name); });
    }
    copy->addAction(rel, [rel] { QApplication::clipboard()->setText(rel); });
    copy->addAction(abs, [abs] { QApplication::clipboard()->setText(abs); });

    addSeparator();

    // History
    QAction *history = addAction(
        tr("Filter History"), [view, file] { view->setPathspec(file); });
    history->setEnabled(single);

    // Navigate
    QMenu *navigate = addMenu(tr("Navigate to"));
    navigate->menuAction()->setEnabled(single);
    QAction *nextAct = navigate->addAction(tr("Next Revision"));
    connect(nextAct, &QAction::triggered, [view, file] {
      if (git::Commit next = view->nextRevision(file)) {
        view->selectCommit(next, file);
      } else {
        warnRevisionNotFound(view, tr("next"), file);
      }
    });

    QAction *prevAct = navigate->addAction(tr("Previous Revision"));
    connect(prevAct, &QAction::triggered, [view, file] {
      if (git::Commit prev = view->previousRevision(file)) {
        view->selectCommit(prev, file);
      } else {
        warnRevisionNotFound(view, tr("previous"), file);
      }
    });

    if (single && index.isValid() && index.isStaged(file)) {
      addSeparator();

      // Executable
      git_filemode_t mode = index.mode(file);
      bool exe = (mode == GIT_FILEMODE_BLOB_EXECUTABLE);
      QString exeName = exe ? tr("Unset Executable") : tr("Set Executable");
      QAction *exeAct = addAction(exeName, [index, file, exe] {
        git::Index(index).setMode(file, exe ? GIT_FILEMODE_BLOB
                                            : GIT_FILEMODE_BLOB_EXECUTABLE);
      });

      exeAct->setEnabled(exe || mode == GIT_FILEMODE_BLOB);
    }
  }
}

void FileContextMenu::handleUncommittedChanges(const git::Index &index,
                                               const QStringList &files) {
  git::Diff diff = mView->diff();
  git::Repository repo = mView->repo();
  const auto view = mView;

  // The file lists of the details give no index: use the one of the status.
  git::Index status = index.isValid() ? index : diff.index();
  QStringList changed = changedFiles(diff, files);
  if (status.isValid()) {
    // Stage/Unstage
    QStringList staged;
    QStringList unstaged;
    for (const QString &file : changed) {
      switch (status.isStaged(file)) {
        case git::Index::Disabled:
          break;

        case git::Index::Unstaged:
          unstaged.append(file);
          break;

        case git::Index::PartiallyStaged:
          staged.append(file);
          unstaged.append(file);
          break;

        case git::Index::Staged:
          staged.append(file);
          break;

        case git::Index::Conflicted:
          // Taken with Take current or Take incoming below. To stage it would
          // resolve the conflict with the markers in the file.
          break;
      }
    }

    QAction *stage = addAction(tr("Stage"), [status, unstaged] {
      git::Index(status).setStaged(unstaged, true);
    });
    stage->setObjectName("StageAction");
    stage->setEnabled(!unstaged.isEmpty());

    QAction *unstage = addAction(tr("Unstage"), [status, staged] {
      git::Index(status).setStaged(staged, false);
    });
    unstage->setObjectName("UnstageAction");
    unstage->setEnabled(!staged.isEmpty());

    addSeparator();
  }

  // Take one side of the conflicts.
  QStringList conflicted;
  if (status.isValid()) {
    for (const QString &file : files) {
      if (status.isStaged(file) == git::Index::Conflicted)
        conflicted.append(file);
    }
  }

  if (!conflicted.isEmpty()) {
    // Name the sides like editors do: the branch of HEAD, or the one that a
    // rebase replays onto, is current. What comes onto it is incoming.
    QPair<QString, QString> sides = repo.conflictSides();
    auto text = [](const QString &plain, const QString &named, QString name) {
      // An ampersand would underline the next letter.
      return name.isEmpty() ? plain : named.arg(name.replace('&', "&&"));
    };

    addAction(text(tr("Take current"), tr("Take current (%1)"), sides.first),
              [view, conflicted] {
                view->takeConflictSide(conflicted, git::Index::Ours);
              });
    addAction(
        text(tr("Take incoming"), tr("Take incoming (%1)"), sides.second),
        [view, conflicted] {
          view->takeConflictSide(conflicted, git::Index::Theirs);
        });

    addSeparator();
  }

  // Stash
  QStringList stashable = stashableFiles(repo, diff, changed);
  QAction *stash = addAction(
      tr("Stash"), [view, stashable] { view->promptToStash(stashable); });
  stash->setObjectName("StashAction");
  stash->setEnabled(!stashable.isEmpty());

  // Discard
  QStringList modified;
  QStringList untracked;
  // copied from DiffTreeModel.cpp
  // handle submodules
  auto s = repo.submodules();
  QList<git::Submodule> submodules;
  QStringList filePatches;
  for (auto trackedPatch : files) {
    bool is_submodule = false;
    for (auto submodule : s) {
      if (submodule.path() == trackedPatch) {
        is_submodule = true;
        submodules.append(submodule);
        break;
      }
    }
    if (!is_submodule)
      filePatches.append(trackedPatch);
  }

  // handle files not submodules
  for (const QString &file : filePatches) {
    handlePath(repo, file, diff, modified, untracked);
  }

  QAction *discard =
      addAction(tr("Discard Changes"), [view, modified, submodules] {
        ConfirmDialog *dialog = new ConfirmDialog(view);
        dialog->setAttribute(Qt::WA_DeleteOnClose);
        dialog->setTitle(tr("Discard Changes?"));
        dialog->setText(tr("Are you sure you want to discard changes in "
                           "the selected files?"));
        dialog->setInformativeText(tr("This action cannot be undone."));
        QString detailedText = modified.join('\n');
        for (const auto &s : submodules)
          detailedText += s.path() + " " + tr("(Submodule)") + "\n";
        dialog->setDetailedText(detailedText.trimmed());
        dialog->setAcceptText(tr("Discard Changes"));
        dialog->setDanger(true);

        connect(dialog, &QDialog::accepted, [view, modified, submodules] {
          git::Repository repo = view->repo();
          int strategy = GIT_CHECKOUT_FORCE;
          bool discarded = true;
          if (modified.count() && !view->runBusy([&] {
                discarded =
                    repo.checkout(git::Commit(), nullptr, modified, strategy);
              }))
            return;

          if (!discarded) {
            QString text = tr("%1 files").arg(modified.size());
            LogEntry *parent = view->addLogEntry(text, tr("Discard"));
            view->error(parent, tr("discard"), text);
          }
          view->updateSubmodules(submodules, true, false, true);

          if (submodules.isEmpty())
            view->refresh();
        });

        dialog->open();
      });
  discard->setEnabled(!modified.isEmpty() || submodules.count());
  mDiscardAction = discard;

  QAction *remove = addAction(tr("Remove Untracked Files"),
                              [view, untracked] { view->clean(untracked); });
  remove->setObjectName("RemoveAction");
  remove->setEnabled(!untracked.isEmpty());

  // Ignore
  QAction *ignore = addAction(tr("Ignore"));
  ignore->setObjectName("IgnoreAction");
  connect(ignore, &QAction::triggered, this, &FileContextMenu::ignoreFile);
  for (const QString &file : files) {
    int index = diff.indexOf(file);
    if (index < 0)
      continue;

    if (diff.status(index) != GIT_DELTA_UNTRACKED) {
      ignore->setEnabled(false);
      break;
    }
  }
}

void FileContextMenu::handleCommits(const QList<git::Commit> &commits,
                                    const QStringList &files) {
  // because this might not live anymore
  // when the lambdas are handled
  const auto view = mView;
  git::Repository repo = view->repo();

  // Checkout
  QAction *checkout = addAction(tr("Checkout"), [view, files] {
    view->checkout(view->commits().first(), files);
    view->setViewMode(RepoView::DoubleTree);
  });

  // Checkout to ...
  QAction *checkoutTo =
      addAction(tr("Save Selected Version as ..."), [this, view, files] {
        QFileDialog d(this); // TODO: this might not live anymore??
        d.setFileMode(QFileDialog::FileMode::Directory);
        d.setOption(QFileDialog::ShowDirsOnly);
        d.setWindowTitle(tr("Select new file directory"));
        if (d.exec()) {
          const auto folder = d.selectedFiles().first();
          const auto save =
              view->addLogEntry(tr("Saving files"),
                                tr("Saving files of selected version to disk"));
          for (const auto &file : files) {
            const auto saveFile = view->addLogEntry(
                tr("Save file %1").arg(file), "Save file", save);
            // assumption. file is a file not a folder!
            if (!exportFile(view, folder, file))
              view->error(saveFile, "save file", file, tr("Invalid Blob"));
          }
          view->setViewMode(RepoView::DoubleTree);
        }
        return true;
      });

  QAction *open = addAction(tr("Open this version"), [this, view, files] {
    QString folder = QDir::tempPath();
    const auto &file = files.first();
    auto filename = file.split("/").last();

    auto logentry =
        view->addLogEntry(tr("Opening file"), tr("Open %1").arg(filename));

    if (exportFile(view, folder, file))
      QDesktopServices::openUrl(QUrl::fromLocalFile(
          QFileInfo(folder + "/" + filename).absoluteFilePath()));
    else
      view->error(logentry, tr("open file"), filename, tr("Blob is invalid."));
  });

  // should show a dialog to select an application
  // Don't forgett to uncomment "openWith->setEnabled(!isBare);" below
  //	QAction *openWith = addAction(tr("Open this Version with ..."),
  //[this,
  // view, files] { 	  QString folder = QDir::tempPath(); const auto&
  // file = files.first(); 	  auto filename = file.split("/").last();

  //	  auto logentry = view->addLogEntry(tr("Opening file with ..."),
  // tr("Open ") + filename);

  //	  if (exportFile(view, folder, file))
  //		QDesktopServices::openUrl(QUrl::fromLocalFile(QFileInfo(folder
  //+
  //"/"
  //+ filename).absoluteFilePath())); 	  else
  // view->error(logentry, tr("open file"), filename, tr("Blob is
  // invalid."));
  //	});

  auto isBare = view->repo().isBare();
  const auto blob = view->commits().first().blob(files.first());
  checkout->setEnabled(!isBare);
  checkout->setToolTip(!isBare ? ""
                               : tr("Unable to checkout bare repositories"));
  checkoutTo->setEnabled(!isBare && blob.isValid());
  checkoutTo->setToolTip(!isBare ? ""
                                 : tr("Unable to checkout bare repositories"));
  open->setEnabled(!isBare && blob.isValid() && files.size() == 1);
  open->setToolTip(!isBare ? ""
                           : tr("Unable to open files from bare repository"));
  // openWith->setEnabled(!isBare && blob.isValid());

  /* disable checkout if the file is already
   * in the current working directory */
  git::Commit commit = commits.first();
  for (const QString &file : files) {
    if (commit.tree().id(file) == repo.workdirId(file)) {
      checkout->setEnabled(false);
      checkout->setToolTip(
          tr("The file is already in the current working directory"));
      break;
    }
  }
}

void FileContextMenu::ignoreFile() {
  if (!mFiles.count())
    return;

  auto d = new IgnoreDialog(mFiles.join('\n'), parentWidget());
  d->setAttribute(Qt::WA_DeleteOnClose);

  auto *view = mView;
  connect(d, &QDialog::accepted, [d, view]() {
    auto ignore = d->ignoreText();
    if (!ignore.isEmpty())
      view->ignore(ignore);
  });

  d->open();
}

bool FileContextMenu::exportFile(const RepoView *view, const QString &folder,
                                 const QString &file) {
  const auto blob = view->commits().first().blob(file);
  if (!blob.isValid())
    return false;

  auto filename = file.split("/").last();
  QFile f(folder + "/" + filename);
  if (!f.open(QFile::ReadWrite))
    return false;

  f.write(blob.content());
  f.close();
  return true;
}

QAction *
FileContextMenu::addExternalToolsAction(const QList<ExternalTool *> &tools) {
  if (tools.isEmpty())
    return nullptr;

  // Add action.
  QAction *action = addAction(tools.first()->name(), [this, tools] {
    for (ExternalTool *tool : tools) {
      if (tool->start())
        return;

      QString kind;
      switch (tool->kind()) {
        case ExternalTool::Show:
          return;

        case ExternalTool::Edit:
          kind = tr("edit");
          break;

        case ExternalTool::Diff:
          kind = tr("diff");
          break;

        case ExternalTool::Merge:
          kind = tr("merge");
          break;
      }

      QString title = tr("External Tool Not Found");
      QString text = tr("Failed to execute external %1 tool.");
      ConfirmDialog::warning(this, title, text.arg(kind));
      SettingsDialog::openSharedInstance(SettingsDialog::Tools);
    }
  });

  // Disable for several files, or if any tools are invalid.
  if (mFiles.size() > 1)
    action->setEnabled(false);
  for (ExternalTool *tool : tools) {
    if (!tool->isValid()) {
      action->setEnabled(false);
      break;
    }
  }
  return action->isEnabled() ? action : nullptr;
}
