//
//          Copyright (c) 2016, Scientific Toolworks, Inc.
//
// This software is licensed under the MIT License. The LICENSE.md file
// describes the conditions under which this software may be distributed.
//
// Author: Jason Haslam
//

#include "RepoView.h"
#include "CommitList.h"
#include "DetailView.h"
#include "EditorWindow.h"
#include "FileEditor.h"
#include "FileContextMenu.h"
#include "History.h"
#include "PullRequestList.h"
#include "InteractiveRebase.h"
#include "MainWindow.h"
#include "MenuBar.h"
#include "qtsupport.h"
#include "RefDrop.h"
#include "RefsPanel.h"
#include "TreeModel.h"
#include "UndoHistory.h"
#include "qml/QmlSupport.h"
#include "RemoteCallbacks.h"
#include "SearchField.h"
#include "ToolBar.h"
#include "Debug.h"
#include "app/Application.h"
#include "conf/Settings.h"
#include "dialogs/AmendDialog.h"
#include "dialogs/CheckoutDialog.h"
#include "dialogs/CommitDialog.h"
#include "dialogs/ConfirmDialog.h"
#include "dialogs/DeleteBranchDialog.h"
#include "dialogs/DeleteTagDialog.h"
#include "dialogs/NewBranchDialog.h"
#include "dialogs/RemoteDialog.h"
#include "dialogs/RenameBranchDialog.h"
#include "dialogs/SettingsDialog.h"
#include "dialogs/TagDialog.h"
#include "git/Config.h"
#include "git/Index.h"
#include "git/Rebase.h"
#include "git/RevWalk.h"
#include "git/Rewrite.h"
#include "git/Signature.h"
#include "git/TagRef.h"
#include "git/Tree.h"
#include "git/Signature.h"
#include "git2/merge.h"
#include "host/Accounts.h"
#include "index/Index.h"
#include "log/LogEntry.h"
#include "LogPanel.h"
#include "tools/ShowTool.h"
#include "watcher/RepositoryWatcher.h"
#include <QApplication>
#include <QCheckBox>
#include <QCloseEvent>
#include <QDesktopServices>
#include <QEventLoop>
#include <QtNetwork>
#include <QPushButton>
#include <QQmlContext>
#include <QQuickItem>
#include <QSettings>
#include <QShortcut>
#include <QUrl>
#include <QUrlQuery>
#include <QVBoxLayout>
#include <QtConcurrent>

#if defined(Q_OS_WIN)
#include <windows.h>
#include <memory>
#endif

namespace {

const QString kMsgFmt = "%1 - <span style='color: gray'>%2</span>";

QString msg(const git::Commit &commit) {
  QString summary = commit.summary(git::Commit::SubstituteEmoji);
  return kMsgFmt.arg(commit.link(), summary);
}

class CheckoutCallbacks : public QObject,
                          public git::Repository::CheckoutCallbacks {
  Q_OBJECT

public:
  CheckoutCallbacks(LogEntry *log, int flags, QObject *parent = nullptr)
      : QObject(parent), mLog(log), mFlags(flags) {
    // Connect with automatic type: the checkout may run on another thread.
    connect(this, &CheckoutCallbacks::queueNotify, this,
            &CheckoutCallbacks::notifyImpl);
    connect(this, &CheckoutCallbacks::queueProgress, this,
            &CheckoutCallbacks::progressImpl);
  }

  QStringList conflicts() const { return mConflicts; }

  int flags() const override { return mFlags | GIT_CHECKOUT_NOTIFY_CONFLICT; }

  bool notify(char status, const QString &path) override {
    emit queueNotify(status, path);
    return true;
  }

  void progress(const QString &path, int current, int total) override {
    Q_UNUSED(path)
    emit queueProgress(current, total);
  }

signals:
  void queueNotify(char status, const QString &path);
  void queueProgress(int current, int total);

private:
  void progressImpl(int current, int total) {
    // Add entries all at once.
    if (current == total && !mEntries.isEmpty())
      mLog->addEntries(mEntries);
  }

  void notifyImpl(char status, const QString &path) {
    LogEntry *entry = new LogEntry(LogEntry::File, path, QString());
    entry->setStatus(status);
    mEntries.append(entry);

    if (status == '!')
      mConflicts.append(path);
  }

  LogEntry *mLog;
  int mFlags;

  QStringList mConflicts;
  QList<LogEntry *> mEntries;
};

// Drops the input of the application while it's installed on it.
class InputBlocker : public QObject {
protected:
  bool eventFilter(QObject *watched, QEvent *event) override {
    switch (event->type()) {
      case QEvent::KeyPress:
      case QEvent::KeyRelease:
      case QEvent::ShortcutOverride:
      case QEvent::Shortcut:
      case QEvent::MouseButtonPress:
      case QEvent::MouseButtonRelease:
      case QEvent::MouseButtonDblClick:
      case QEvent::Wheel:
      case QEvent::ContextMenu:
      case QEvent::TouchBegin:
      case QEvent::TouchUpdate:
      case QEvent::TouchEnd:
      // Closing the window would delete the view that waits.
      case QEvent::Close:
        return true;

      default:
        return QObject::eventFilter(watched, event);
    }
  }
};

class ScopedCollapse {
public:
  ScopedCollapse(LogPanel *panel) : mPanel(panel) {
    mPanel->setCollapseEnabled(false);
  }

  ~ScopedCollapse() { mPanel->setCollapseEnabled(true); }

private:
  LogPanel *mPanel;
};

} // namespace

RepoView::RepoView(const git::Repository &repo, MainWindow *parent)
    : QWidget(parent), mRepo(repo) {
  // The page is drawn by the view of the main window. This widget is only
  // the parent of the dialogs of the repository.
  setAttribute(Qt::WA_DeleteOnClose);

  // Start (or restart) indexing after any reference is updated.
  git::RepositoryNotifier *notifier = repo.notifier();
  connect(notifier, &git::RepositoryNotifier::referenceUpdated, this,
          &RepoView::startIndexing);

  MenuBar *menuBar = MenuBar::instance(parent);
  connect(this, &RepoView::statusChanged, menuBar, &MenuBar::updateStash);
  connect(notifier, &git::RepositoryNotifier::stateChanged, menuBar,
          &MenuBar::updateBranch);
  connect(notifier, &git::RepositoryNotifier::rebaseInitError, this,
          &RepoView::rebaseInitError);
  connect(notifier, &git::RepositoryNotifier::rebaseAboutToRebase, this,
          &RepoView::rebaseAboutToRebase);
  connect(notifier, &git::RepositoryNotifier::rebaseCommitInvalid, this,
          &RepoView::rebaseCommitInvalid);
  connect(notifier, &git::RepositoryNotifier::rebaseFinished, this,
          &RepoView::rebaseFinished);
  connect(notifier, &git::RepositoryNotifier::rebaseCommitSuccess, this,
          &RepoView::rebaseCommitSuccess);
  connect(notifier, &git::RepositoryNotifier::rebaseConflict, this,
          &RepoView::rebaseConflict);

  ToolBar *toolBar = parent->toolBar();
  connect(this, &RepoView::statusChanged, toolBar, &ToolBar::updateStash);

  // Initialize index.
  mIndex = new Index(repo, this, Index::Load::Later);
  SearchField *searchField = toolBar->searchField();
  connect(&mIndexer, &QProcess::started, this, [searchField] {
    searchField->setPlaceholderText(tr("Indexing..."));
  });
  using Signal = void (QProcess::*)(int, QProcess::ExitStatus);
  auto signal = static_cast<Signal>(&QProcess::finished);
  connect(&mIndexer, signal, this,
          [this, searchField](int code, QProcess::ExitStatus status) {
            Q_UNUSED(code)

            searchField->setPlaceholderText(tr("Search"));
            if (status == QProcess::CrashExit) {
              QString text =
                  tr("The indexer worker process crashed. If this problem "
                     "persists please contact us at <TODO: "
                     "replace.support@gitahead.com>.");
              addLogEntry(text, tr("Indexer Crashed"));
            }

            if (mRestartIndexer) {
              mRestartIndexer = false;
              startIndexing();
            }
          });

  // Forward indexer stderr. Read from stdout.
  mIndexer.setProcessChannelMode(QProcess::ForwardedErrorChannel);
  connect(&mIndexer, &QProcess::readyReadStandardOutput, this, [this] {
    mIndexer.readAllStandardOutput();
    mIndex->reset();
  });

  // Initialize history.
  mHistory = new History(this);
  connect(mHistory, &History::changed, toolBar, &ToolBar::updateHistory);
  connect(mHistory, &History::changed, menuBar, &MenuBar::updateHistory);

  // Record the actions that can be undone.
  mUndo = new UndoHistory(this);
  connect(mUndo, &UndoHistory::changed, toolBar, &ToolBar::updateUndo);
  connect(mUndo, &UndoHistory::changed, menuBar, &MenuBar::updateUndoRedo);
  connect(this, &RepoView::statusChanged, [this](bool dirty) {
    if (!dirty)
      mHistory->clean();
  });

  // Create reference panel.
  mRefs = new RefsPanel(repo, this);
  connect(mRefs, &RefsPanel::referenceChanged, menuBar, &MenuBar::updateBranch);

  // Select HEAD branch when it changes.
  connect(notifier, &git::RepositoryNotifier::referenceUpdated, this,
          [this](const git::Reference &ref) {
            if (ref.isValid() && ref.isHead()) {
              mCommits->suppressResetWalker(true);
              mRefs->select(ref, false);
              mCommits->suppressResetWalker(false);
              // Invalidate submodule cache when the HEAD changes.
              mRepo.invalidateSubmoduleCache();
            }
          });

  // Create the model of the pathspec file tree.
  mPathModel = new TreeModel(repo, this);
  if (git::Reference head = repo.head())
    mPathModel->setTree(head.target().tree());
  connect(notifier, &git::RepositoryNotifier::referenceUpdated, this,
          [this](const git::Reference &ref) {
            if (ref.isValid() && ref.isHead())
              mPathModel->setTree(ref.target().tree());
          });

  // Create commit list.
  mCommits = new CommitList(mIndex, this);

  connect(mRefs, &RefsPanel::referenceChanged, mCommits,
          &CommitList::setReference);
  connect(mRefs, &RefsPanel::referenceSelected, mCommits,
          &CommitList::selectReference);
  connect(mRefs, &RefsPanel::stashSelected, mCommits, &CommitList::selectRow);

  // The references panel marks the soloed branches.
  mRefs->setSolo(mCommits->solo());
  connect(mCommits, &CommitList::soloChanged, mRefs,
          [this] { mRefs->setSolo(mCommits->solo()); });

  // And the hidden ones.
  static_cast<RefsModel *>(mRefs->model())->setHidden(mCommits->hidden());
  connect(mCommits, &CommitList::hiddenChanged, mRefs, [this] {
    static_cast<RefsModel *>(mRefs->model())->setHidden(mCommits->hidden());
  });
  connect(mCommits, &CommitList::statusChanged, this, &RepoView::statusChanged);
  connect(mCommits, &CommitList::loadingChanged, this,
          &RepoView::loadingChanged);

  // Respond to search query change.
  connect(searchField, &SearchField::textChanged, mCommits,
          &CommitList::setFilter);
  connect(mIndex, &Index::indexReset, this,
          [this, searchField] { mCommits->setFilter(searchField->text()); });

  mDetails = new DetailView(repo, this);

  // Drag and drop branches onto others, and rebase them interactively.
  mRefDrop = new RefDrop(this);
  mInteractiveRebase = new InteractiveRebase(this);

  // List the open pull requests in the references panel.
  mPullRequests = new PullRequestList(this);
  static_cast<RefsModel *>(mRefs->model())->setPullRequests(mPullRequests);

  // Create log.
  mLogRoot = new LogEntry(this);
  mLogPanel = new LogPanel(mLogRoot, this);

  // Create the QML page with the reference panel, the commit graph, the
  // diff and the details in the view of the window.
  mPage = parent->createPage(
      "RepoPage",
      {{"repoView", QVariant::fromValue<QObject *>(this)},
       {"refsPanel", QVariant::fromValue<QObject *>(mRefs)},
       {"commitList", QVariant::fromValue<QObject *>(mCommits)},
       {"detailView", QVariant::fromValue<QObject *>(mDetails)},
       {"logPanel", QVariant::fromValue<QObject *>(mLogPanel)},
       {"refDrop", QVariant::fromValue<QObject *>(mRefDrop)},
       {"interactiveRebase",
        QVariant::fromValue<QObject *>(mInteractiveRebase)},
       {"pullRequests", QVariant::fromValue<QObject *>(mPullRequests)}},
      this, &mPageContext);

  // Respond to diff/tree mode change.
  connect(mDetails, &DetailView::viewModeChanged, this,
          [this](ViewMode mode, bool spontaneous) {
            Q_UNUSED(mode)

            // Update interface.
            this->toolBar()->updateView();
            MenuBar::instance(this)->updateView();

            // Fake a commit list selection change.
            mCommits->resetSelection(spontaneous);
          });

  // Respond to commit list selection change.
  connect(mCommits, &CommitList::diffSelected, this, &RepoView::diffSelected,
          Qt::ConnectionType::DirectConnection);
  connect(mCommits, &CommitList::diffLoading, mDetails,
          &DetailView::setLoading);

  // Refresh the diff when a whole directory is added to the index.
  // FIXME: This is a workaround.
  connect(notifier, &git::RepositoryNotifier::directoryStaged, this,
          QOverload<>::of(&RepoView::refresh), Qt::QueuedConnection);
  connect(notifier, &git::RepositoryNotifier::directoryAboutToBeStaged, this,
          [this](const QString &dir, int count, bool &allow) {
            if (!Settings::instance()->prompt(Prompt::Kind::Directories))
              return;

            QString title = tr("Stage Directory?");
            QString text = tr("Are you sure you want to stage '%1'?");
            QString info = tr("This will result in the addition of %1 files.");
            QString arg =
                (count < 0) ? tr("more than 100") : QString::number(count);
            ConfirmDialog dialog(this);
            dialog.setTitle(title);
            dialog.setText(text.arg(dir));
            dialog.setInformativeText(info.arg(arg));
            dialog.setAcceptText(tr("Stage Directory"));
            dialog.setCheckText(tr("Stop prompting to stage directories"));

            allow = (dialog.exec() == QDialog::Accepted);
            if (dialog.isChecked())
              Settings::instance()->setPrompt(Prompt::Kind::Directories, false);
          });

  // large file size warning
  connect(notifier, &git::RepositoryNotifier::largeFileAboutToBeStaged, this,
          [this](const QString &file, int size, bool &allow) {
            if (!Settings::instance()->prompt(Prompt::Kind::LargeFiles))
              return;

            QString title = tr("Stage Large File?");
            QString fmt =
                tr("Are you sure you want to stage '%1' with a size of %2?");
            QString text = fmt.arg(file, locale().formattedDataSize(size));
            ConfirmDialog dialog(this);
            dialog.setTitle(title);
            dialog.setText(text);
            dialog.setAcceptText(tr("Stage"));

            int track = -1;
            if (this->repo().lfsIsInitialized()) {
              track = dialog.addButton(tr("Track with LFS"));
              dialog.setInformativeText(
                  tr("This repository has LFS enabled. Do you "
                     "want to track the file with LFS instead?"));
            }

            dialog.setCheckText(tr("Stop prompting to stage large files"));

            allow = (dialog.exec() == QDialog::Accepted);
            if (dialog.isChecked())
              Settings::instance()->setPrompt(Prompt::Kind::LargeFiles, false);

            if (track >= 0 && dialog.clickedButton() == track)
              configureSettings(ConfigDialog::Lfs);
          });

  // Refresh when the workdir changes.
  RepositoryWatcher *watcher = new RepositoryWatcher(repo, this);
  connect(mCommits, &CommitList::statusStarted, watcher,
          &RepositoryWatcher::cancelPendingNotification);

  // Notice the references that other programs change: the watcher reports
  // their files on some systems, and the user comes back to the window.
  connect(notifier, &git::RepositoryNotifier::workdirChanged, this,
          &RepoView::checkReferences);
  connect(qApp, &QGuiApplication::applicationStateChanged, this,
          [this](Qt::ApplicationState state) {
            if (state == Qt::ApplicationActive)
              checkReferences();
          });

  // The changes of the view itself are known. Look at the references right
  // away: a flag would hide the changes that other programs make later, until
  // the next check.
  mReferences = references();
  auto changed = [this] { mReferences = references(); };
  connect(notifier, &git::RepositoryNotifier::referenceUpdated, this, changed);
  connect(notifier, &git::RepositoryNotifier::referenceAdded, this, changed);
  connect(notifier, &git::RepositoryNotifier::referenceRemoved, this, changed);

  // Make failures visible: open the log at the failed entry, and alert on the
  // page and the log button until the user acknowledges them.
  connect(mLogRoot, &LogEntry::errorInserted, this, [this](LogEntry *error) {
    suspendLogTimer();
    setLogVisible(true);
    mLogPanel->reveal(error);
    mLogPanel->addAlert(error);
  });
  connect(mLogPanel, &LogPanel::showRequested, this, [this] {
    suspendLogTimer();
    setLogVisible(true);
  });
  connect(mLogPanel, &LogPanel::alertChanged, this,
          [this] { this->toolBar()->updateView(); });
  connect(mLogPanel, &LogPanel::linkActivated, this, &RepoView::visitLink);
  connect(mLogPanel, &LogPanel::operationCanceled, this,
          &RepoView::cancelRemoteTransfer);
  connect(mLogPanel, &LogPanel::closeRequested, this,
          [this] { setLogVisible(false); });

  mLogTimer.setSingleShot(true);
  connect(&mLogTimer, &QTimer::timeout, this, [this] { setLogVisible(false); });

  connect(notifier, &git::RepositoryNotifier::indexStageError, this,
          [this](bool staged, const QString &errors) {
            QStringList lines = errors.trimmed().split('\n');
            QString text = staged ? tr("Unable to stage - %1")
                                  : tr("Unable to unstage - %1");
            LogEntry *entry = mLogRoot->addEntry(LogEntry::Error,
                                                 text.arg(lines.takeFirst()));
            for (const QString &line : lines)
              entry->addEntry(line.startsWith("hint:") ? LogEntry::Hint
                                                       : LogEntry::File,
                              line);
          });
  connect(
      notifier, &git::RepositoryNotifier::gitCommandFailed, this,
      [this](const QString &action, const QString &errors) {
        QStringList lines = errors.trimmed().split('\n');
        LogEntry *entry =
            mLogRoot->addEntry(LogEntry::Error, tr("Unable to %1").arg(action));
        for (const QString &line : lines)
          entry->addEntry(
              line.startsWith("hint:") ? LogEntry::Hint : LogEntry::File, line);
      });

  QObject *context = new QObject(this);
  connect(notifier, &git::RepositoryNotifier::lfsNotFound, context,
          [this, context] {
            QString text = tr("Git LFS was not found on the PATH. "
                              "<a href='https://git-lfs.github.com'>"
                              "Install Git LFS</a> to use LFS integration.");
            mLogRoot->addEntry(LogEntry::Error, text);
            delete context; // Disconnect after the first error.
          });

  // Automatically hide the log when the model changes.
  connect(mLogPanel->model(), &QAbstractItemModel::rowsInserted, this,
          &RepoView::startLogTimer);
  connect(mLogPanel->model(), &QAbstractItemModel::dataChanged, this,
          &RepoView::startLogTimer);

  // Connect automatic fetch timer.
  connect(&mFetchTimer, &QTimer::timeout, this,
          [this] { fetch(git::Remote(), false, false); });
}

void RepoView::diffSelected(const git::Diff diff, const QString &file,
                            bool spontaneous) {
  git::Diff diff2 = diff;
  mHistory->update(diff.isValid() ? location() : Location(),
                   spontaneous); // TODO: why this changes diff?
  mDetails->setDiff(diff2, file, mPathspec);
}

RepoView::~RepoView() {
  // A remote operation still runs on another thread with the callbacks that
  // are deleted with this view. Let it finish first.
  if (mWatcher) {
    if (mCallbacks)
      mCallbacks->setCanceled(true);
    mWatcher->waitForFinished();
  }

  // The QML page references this object, so it has to go first.
  delete mPage;
  delete mPageContext;
}

bool RepoView::runBusy(const std::function<void()> &work) {
  if (mBusy)
    return false;

  mBusy = true;
  emit busyChanged();

  InputBlocker blocker;
  qApp->installEventFilter(&blocker);

  // libgit2 keeps the last error for each thread. Bring the one of 'work'
  // here, where error() reads it, instead of an old one of this thread.
  git::Repository::clearError();
  int kind = GIT_ERROR_NONE;
  QString message;

  QEventLoop loop;
  QFutureWatcher<void> watcher;
  connect(&watcher, &QFutureWatcher<void>::finished, &loop, &QEventLoop::quit);
  watcher.setFuture(QtConcurrent::run([&work, &kind, &message] {
    git::Repository::clearError();
    work();
    kind = git::Repository::lastErrorKind();
    if (kind != GIT_ERROR_NONE)
      message = git::Repository::lastError();
  }));
  loop.exec();

  if (kind != GIT_ERROR_NONE)
    git::Repository::setError(kind, message);

  qApp->removeEventFilter(&blocker);

  mBusy = false;
  emit busyChanged();

  // Index what the operation changed after the caller is done, which may
  // start another one.
  if (mIndexPending) {
    mIndexPending = false;
    QTimer::singleShot(0, this, &RepoView::startIndexing);
  }

  return true;
}

QString RepoView::references() const {
  git::Reference head = mRepo.head();
  QStringList state(head.isValid() ? head.qualifiedName() + ' ' +
                                         head.targetId().toString()
                                   : mRepo.unbornHeadName());
  for (const git::Reference &ref : mRepo.refs())
    state.append(ref.qualifiedName() + ' ' + ref.targetId().toString());

  return state.join('\n');
}

void RepoView::checkReferences() {
  QString state = references();
  if (state == mReferences)
    return;

  mReferences = state;
  refresh(false);
}

QPoint RepoView::mapFromPage(qreal x, qreal y) const {
  return static_cast<MainWindow *>(window())->mapFromScene(x, y);
}

void RepoView::setPageVisible(bool visible) {
  if (!mPage || visible == mPage->isVisible())
    return;

  mPage->setVisible(visible);
  if (!visible)
    return;

  mPage->forceActiveFocus();

  // Start background tasks after showing for the first time.
  if (!mShown) {
    mShown = true;
    startIndexing();
    startFetchTimer();
  }
}

void RepoView::clean(const QStringList &untracked) {
  QString singular = tr("untracked file");
  QString plural = tr("untracked files");
  QString phrase = (untracked.count() == 1) ? singular : plural;
  ConfirmDialog *dialog = new ConfirmDialog(this);
  dialog->setAttribute(Qt::WA_DeleteOnClose);
  dialog->setTitle(tr("Remove Untracked Files"));
  dialog->setText(
      tr("Remove %1 %2?").arg(QString::number(untracked.count()), phrase));
  dialog->setInformativeText(tr("This action cannot be undone."));
  dialog->setDetailedText(untracked.join('\n'));
  dialog->setAcceptText(tr("Remove"));
  dialog->setDanger(true);

  connect(dialog, &QDialog::accepted, this, [this, untracked] {
    for (const QString &name : untracked)
      repo().clean(name);
  });

  dialog->show();
}

void RepoView::takeConflictSide(const QStringList &files,
                                git::Index::Side side) {
  bool ours = (side == git::Index::Ours);
  ConfirmDialog *dialog = new ConfirmDialog(this);
  dialog->setAttribute(Qt::WA_DeleteOnClose);
  dialog->setTitle(ours ? tr("Take Current?") : tr("Take Incoming?"));
  dialog->setText(
      ours ? tr("Resolve the conflicts with the current version of the files?")
           : tr("Resolve the conflicts with the incoming version of the "
                "files?"));
  dialog->setInformativeText(
      ours ? tr("The incoming changes and your edits of the conflicts are "
                "lost.")
           : tr("The current changes and your edits of the conflicts are "
                "lost."));
  dialog->setDetailedText(files.join('\n'));
  dialog->setAcceptText(ours ? tr("Take Current") : tr("Take Incoming"));
  dialog->setDanger(true);

  connect(dialog, &QDialog::accepted, this, [this, files, side] {
    mRepo.index().takeSide(files, side);
    refresh();
  });

  dialog->show();
}

void RepoView::selectHead() { mRefs->select(mRepo.head()); }

void RepoView::selectFirstCommit() { mCommits->selectFirstCommit(); }

void RepoView::commit(bool force) { mDetails->commit(force); }

bool RepoView::isCommitEnabled() const { return mDetails->isCommitEnabled(); }

void RepoView::stage() { mDetails->stage(); }

bool RepoView::isStageEnabled() const { return mDetails->isStageEnabled(); }

void RepoView::unstage() { mDetails->unstage(); }

bool RepoView::isUnstageEnabled() const { return mDetails->isUnstageEnabled(); }

RepoView::ViewMode RepoView::viewMode() const { return mDetails->viewMode(); }

void RepoView::setViewMode(ViewMode mode) { mDetails->setViewMode(mode, true); }

bool RepoView::isLoading() const { return mCommits->isLoading(); }

bool RepoView::isWorkingDirectoryDirty() const {
  git::Diff status = mCommits->status();
  if (!status.isValid())
    return false;

  int count = status.count();
  for (int i = 0; i < count; ++i) {
    if (status.status(i) != GIT_DELTA_UNTRACKED)
      return true;
  }

  return false;
}

bool RepoView::canStash() const {
  if (isWorkingDirectoryDirty())
    return true;

  // Only untracked files are left in the status.
  git::Diff status = mCommits->status();
  return status.isValid() && status.count() > 0 &&
         Settings::instance()->value(Setting::Id::StashUntracked).toBool();
}

git::Reference RepoView::reference() const { return mRefs->currentReference(); }

void RepoView::selectReference(const git::Reference &ref) {
  mRefs->select(ref);
}

QList<git::Commit> RepoView::commits() const {
  return mCommits->selectedCommits();
}

git::Diff RepoView::diff() const { return mCommits->selectedDiff(); }

git::Tree RepoView::tree() const {
  QList<git::Commit> commits = mCommits->selectedCommits();
  if (!commits.isEmpty())
    return commits.first().tree();

  git::Diff diff = mCommits->selectedDiff();
  return diff.isValid() ? mRepo.index().writeTree() : git::Tree();
}

void RepoView::cancelRemoteTransfer() {
  if (!mCallbacks)
    return;

  // git stops soon, and the log tells how the transfer ended.
  mCallbacks->setCanceled(true);
}

void RepoView::cancelBackgroundTasks() {
  cancelIndexing();
  cancelRemoteTransfer();
  QCoreApplication::processEvents();
  if (mWatcher && mWatcher->isRunning())
    mWatcher->waitForFinished();
  mCommits->cancelStatus();
  mDetails->cancelBackgroundTasks();
}

void RepoView::visitLink(const QString &link) {
  ScopedCollapse collapse(mLogPanel);
  (void)collapse;

  QUrl url(link);
  QUrlQuery query(url.query());

  if (url.scheme() == "http" || url.scheme() == "https")
    QDesktopServices::openUrl(url);

  // Lookup reference.
  git::Reference ref;
  QString refName = query.queryItemValue("ref");
  if (!refName.isEmpty())
    ref = mRepo.lookupRef(refName);

  // commit id
  if (url.scheme() == "id") {
    if (ref.isValid())
      mRefs->select(ref);
    mCommits->selectRange(url.path(), query.queryItemValue("file"), true);
    return;
  }

  // submodule
  if (url.scheme() == "submodule") {
    openSubmodule(mRepo.lookupSubmodule(url.path()));
    return;
  }

  // actions
  if (url.scheme() != "action")
    return;

  QString action = url.path();
  if (action == "pull") {
    pull();
    return;
  }

  if (action == "push") {
    git::Remote remote;

    QString value = query.queryItemValue("to");
    if (!value.isEmpty())
      remote = mRepo.lookupRemote(value);

    if (query.queryItemValue("force") == "true") {
      promptToForcePush(remote, ref);
    } else {
      bool setUpstream = query.queryItemValue("set-upstream") == "true";
      push(remote, ref, QString(), setUpstream);
    }

    return;
  }

  if (action == "push-to") {
    RemoteDialog *dialog = new RemoteDialog(RemoteDialog::Push, this);
    dialog->open();
  }

  if (action == "add-remote") {
    ConfigDialog *dialog = configureSettings(ConfigDialog::Remotes);
    dialog->addRemote(query.queryItemValue("name"));
    return;
  }

  if (action == "stash") {
    promptToStash();
    return;
  }

  if (action == "unstash") {
    popStash();
    return;
  }

  if (action == "checkout") {
    if (ref.isValid()) {
      checkout(ref, query.queryItemValue("detach") == "true");
    } else {
      promptToCheckout();
    }

    return;
  }

  if (action == "fast-forward") {
    merge(FastForward, ref);
    return;
  }

  // Check for no-ff flag.
  MergeFlags flags;
  if (query.queryItemValue("no-ff") == "true")
    flags |= NoFastForward;

  if (action == "merge") {
    merge(flags | Merge, ref);
    return;
  }

  if (action == "rebase") {
    merge(flags | Rebase, ref);
    return;
  }

  if (action == "config") {
    if (query.queryItemValue("global") == "true") {
      SettingsDialog::openSharedInstance();
    } else {
      configureSettings(ConfigDialog::General);
    }

    return;
  }

  if (action == "amend") {
    amendCommit();
    return;
  }

  if (action == "revert") {
    revert(mRepo.lookupCommit(query.queryItemValue("id")));
    return;
  }

  if (action == "cherry-pick") {
    cherryPick(mRepo.lookupCommit(query.queryItemValue("id")));
    return;
  }

  if (action == "abort") {
    mergeAbort();
    return;
  }

  if (action == "sslverifyrepo") {
    if (mRepo.isValid()) {
      git::Config config = mRepo.gitConfig();
      config.setValue<bool>("http.sslVerify", false);
      ConfirmDialog::information(
          this, tr("Certificate Error"),
          tr("SSL verification disabled for this repository"),
          tr("[http]\n"
             "  sslVerify = false\n\n"
             "was added to %1/config")
              .arg(mRepo.dir().path()))
          ->exec();
    }
    return;
  }

  if (action == "sslverifygit") {
    git::Config config = git::Config::global();
    if (config.isValid()) {
      config.setValue<bool>("http.sslVerify", false);
      ConfirmDialog::information(
          this, tr("Certificate Error"),
          tr("SSL verification disabled for all git repositories"),
          tr("[http]\n"
             "  sslVerify = false\n\n"
             "was added to %1")
              .arg(config.globalPath()))
          ->exec();
    }
    return;
  }
}

Repository *RepoView::remoteRepo() {
  if (mRemoteRepoCached)
    return mRemoteRepo;

  // Look up remote account repository.
  git::Remote remote = mRepo.defaultRemote();
  mRemoteRepo = remote ? Accounts::instance()->lookup(remote.url()) : nullptr;
  mRemoteRepoCached = true;

  if (mRemoteRepo) {
    auto err =
        connect(mRemoteRepo->account(), &Account::pullRequestError, this,
                [this](const QString &name, const QString &message) {
                  LogEntry *parent =
                      addLogEntry(tr("Pull Request"), tr("Create"));
                  error(parent, tr("create pull request"), name, message);
                });

    connect(mRemoteRepo, &Repository::destroyed, this, [this, err] {
      disconnect(err);
      mRemoteRepo = nullptr;
      mRemoteRepoCached = false;
    });
  }

  return mRemoteRepo;
}

void RepoView::lfsInitialize() {
  LogEntry *entry = addLogEntry(tr("Git LFS"), tr("Initialize"));
  if (!mRepo.lfsInitialize()) {
    error(entry, tr("initialize"));
    return;
  }

  entry->addEntry(LogEntry::File, tr("Git LFS initialized."));
}

void RepoView::lfsDeinitialize() {
  LogEntry *entry = addLogEntry(tr("Git LFS"), tr("Deinitialize"));
  if (!mRepo.lfsDeinitialize()) {
    error(entry, tr("deinitialize"));
    return;
  }

  entry->addEntry(LogEntry::File, tr("Git LFS Deinitialized."));
}

bool RepoView::lfsSetLocked(const QStringList &paths, bool lock) {
  QStringList errors;
  QString verb = lock ? tr("Lock") : tr("Unlock");

  for (const QString &path : paths) {
    if (!repo().lfsSetLocked(path, lock))
      errors.append(
          tr("Unable to %1 '%2' - %3")
              .arg(verb.toLower(), path, git::Repository::lastError()));
  }

  if (errors.isEmpty())
    return true;

  LogEntry *entry = addLogEntry(tr("Git LFS"), verb);
  for (const QString &error : errors)
    entry->addEntry(LogEntry::Error, error);

  return false;
}

Location RepoView::location() const {
  git::Reference ref = mRefs->currentReference();
  if (!ref.isValid())
    return Location();

  QString name = ref.qualifiedName();
  RepoView::ViewMode mode = mDetails->viewMode();
  return Location(mode, name, mCommits->selectedRange(), mDetails->file());
}

void RepoView::setLocation(const Location &location) {
  mDetails->setViewMode(location.mode(), false);
  mCommits->selectRange(location.id(), location.file());

  if (git::Reference ref = mRepo.lookupRef(location.ref())) {
    if (git::Reference current = mRefs->currentReference()) {
      if (ref.qualifiedName() != current.qualifiedName())
        mRefs->select(ref);
    }
  }
}

void RepoView::find() { mDetails->find(); }

void RepoView::findNext() { mDetails->findNext(); }

void RepoView::findPrevious() { mDetails->findPrevious(); }

void RepoView::startIndexing() {
  if (!mRepo.appConfig().value<bool>("index.enable", true))
    return;

  // Starting a process took seconds while git wrote thousands of files, and
  // the spinner of the operation stopped. Start after it, see runBusy().
  if (mBusy) {
    mIndexPending = true;
    return;
  }

  if (mIndexer.state() != QProcess::NotRunning) {
    mRestartIndexer = true;
    return;
  }

  QStringList args = {"--notify", "--background", mRepo.dir().path()};
  if (Index::isLoggingEnabled())
    args.prepend("--log");

  QDir dir(QCoreApplication::applicationDirPath());
#ifdef WIN32
  auto indexer_cmd = dir.filePath("gittyup-indexer.exe");
#else
  auto indexer_cmd = dir.filePath("gittyup-indexer");
#endif
  QFileInfo check_file(indexer_cmd);
  if (!check_file.isFile()) {
    Debug("No indexer found: " << indexer_cmd);
  }
  mIndexer.start(indexer_cmd, args);
}

void RepoView::cancelIndexing() {
  if (mIndexer.state() == QProcess::NotRunning)
    return;

  mIndexer.terminate();
  mIndexer.waitForFinished(5000);

  if (mIndexer.state() == QProcess::NotRunning)
    return;

  mIndexer.kill();
  mIndexer.waitForFinished(5000);
}

bool RepoView::isLogVisible() const { return mIsLogVisible; }

int RepoView::logAlertCount() const { return mLogPanel->alertCount(); }

void RepoView::setLogVisible(bool visible) {
  if (visible == mIsLogVisible)
    return;

  mIsLogVisible = visible;

  // The page animates the log sliding in or out.
  mLogPanel->setVisible(visible);

  // Update interface.
  toolBar()->updateView();
  MenuBar::instance(this)->updateView();
}

LogEntry *RepoView::addLogEntry(const QString &text, const QString &title,
                                LogEntry *parent) {
  LogEntry *root = parent ? parent : mLogRoot;
  LogEntry *entry = root->addEntry(text, title);

  // Each action starts with an entry in the log.
  if (!parent && mUndo)
    mUndo->begin(entry);

  return entry;
}

LogEntry *RepoView::error(LogEntry *parent, const QString &action,
                          const QString &name, const QString &defaultError) {
  QString detail = git::Repository::lastError(defaultError);
  QString text = name.isEmpty()
                     ? tr("Unable to %1 - %2").arg(action, detail)
                     : tr("Unable to %1 '%2' - %3").arg(action, name, detail);

  QStringList items = text.split("\\n", Qt::KeepEmptyParts);
  if (items.last() == "\n")
    items.removeLast();

  LogEntry *root = parent->addEntry(LogEntry::Error, items.takeFirst());
  for (const QString &item : items)
    root->addEntry(LogEntry::File, item);

  return root;
}

void RepoView::startFetchTimer() {
  mFetchTimer.stop();

  // Read defaults from global settings.
  Settings *settings = Settings::instance();
  bool enable = settings->value(Setting::Id::FetchAutomatically).toBool();
  int minutes =
      settings->value(Setting::Id::AutomaticFetchPeriodInMinutes).toInt();

  git::Config config = mRepo.appConfig();
  if (!config.value<bool>("autofetch.enable", enable))
    return;

  bool prune = settings->value(Setting::Id::PruneAfterFetch).toBool();
  fetch(git::Remote(), false, false, nullptr, nullptr,
        config.value<bool>("autoprune.enable", prune));

  mFetchTimer.start(config.value<int>("autofetch.minutes", minutes) * 60000);
}

void RepoView::fetchAll() {
  QList<git::Remote> remotes = mRepo.remotes();
  if (remotes.isEmpty())
    return;

  if (remotes.size() == 1) {
    fetch();
    return;
  }

  // Queue up all remotes to fetch them serially.
  QString text = tr("%1 remotes").arg(remotes.size());
  LogEntry *entry = addLogEntry(text, tr("Fetch All"));
  for (const git::Remote &remote : remotes)
    fetch(remote, false, true, entry);
}

QFuture<git::Result> RepoView::fetch(const git::Remote &rmt, bool tags,
                                     bool interactive, LogEntry *parent,
                                     QStringList *submodules) {
  bool prune =
      Settings::instance()->value(Setting::Id::PruneAfterFetch).toBool();
  return fetch(rmt, tags, interactive, parent, submodules,
               mRepo.appConfig().value<bool>("autoprune.enable", prune));
}

QFuture<git::Result> RepoView::fetch(const git::Remote &rmt, bool tags,
                                     bool interactive, LogEntry *parent,
                                     QStringList *submodules, bool prune) {
  if (mWatcher) {
    // Queue fetch.
    connect(mWatcher, &QFutureWatcher<git::Result>::finished, mWatcher,
            [this, rmt, tags, interactive, parent, submodules, prune] {
              fetch(rmt, tags, interactive, parent, submodules, prune);
            });

    return QFuture<git::Result>();
  }

  // Fetch if there's a valid remote, even if HEAD is detached.
  QString title = tr("Fetch");
  git::Remote remote = rmt.isValid() ? rmt : mRepo.defaultRemote();
  QString text = remote.isValid() ? remote.name() : tr("<i>no remote</i>");
  LogEntry *entry = interactive ? addLogEntry(text, title, parent)
                                : new LogEntry(LogEntry::Entry, text,
                                               title); // Create unparented.

  if (!remote.isValid()) {
    QString err =
        tr("Unable to fetch. No upstream is configured for the current "
           "branch, and there isn't a remote called 'origin'.");
    entry->addEntry(LogEntry::Error, err);
    return QFuture<git::Result>();
  }

  mWatcher = new QFutureWatcher<git::Result>(this);
  connect(
      mWatcher, &QFutureWatcher<git::Result>::finished, mWatcher,
      [this, remote, entry, interactive, parent] {
        entry->setBusy(false);

        // A transfer that ended before it was canceled is done.
        git::Result result = mWatcher->result();
        if (mCallbacks->isCanceled() && !result) {
          entry->addEntry(LogEntry::Error, tr("Fetch canceled."));
        } else if (!result) {
          error(entry, tr("fetch from"), remote.name(), result.errorString());
          // Add ssl hint.
          if (result.error() == -GIT_ERROR_SSL) {
            git::Config config =
                mRepo.isValid() ? mRepo.gitConfig() : git::Config::global();
            if (config.value<bool>("http.sslVerify", true)) {
              QString ssl =
                  tr("You may disable ssl verification <a "
                     "href='action:sslverifyrepo'>for this repository</a> "
                     "or overall disable ssl verification <a "
                     "href='action:sslverifygit'>for all repositories</a>.");
              entry->addEntry(LogEntry::Hint, ssl);
            }
          }
        } else {
          if (entry->entries().isEmpty()) {
            entry->addEntry(tr("Everything up-to-date."));
          } else if (!interactive) {
            LogEntry *root = parent ? parent : mLogRoot;
            root->addEntries({entry});
          }
        }

        if (!entry->parent())
          delete entry;

        mWatcher->deleteLater();
        mWatcher = nullptr;
        mCallbacks = nullptr;
      });

  QString url = remote.url();
  mCallbacks = new RemoteCallbacks(RemoteCallbacks::Receive, entry, url,
                                   remote.name(), mWatcher, mRepo);
  connect(mCallbacks, &RemoteCallbacks::referenceUpdated, this,
          &RepoView::notifyReferenceUpdated);

  entry->setBusy(true);
  mWatcher->setFuture(
      QtConcurrent::run([this, remote, tags, submodules, prune] {
        git::Result result = git::Remote(remote).fetch(mCallbacks, tags, prune);

        if (result && submodules) {
          // Scan for unmodified submodules on the fetch thread.
          for (const git::Submodule &submodule : mRepo.submodules()) {
            if (GIT_SUBMODULE_STATUS_IS_UNMODIFIED(
                    mRepo.submoduleStatus(submodule.name())))
              submodules->append(submodule.name());
          }
        }

        return result;
      }));

  return mWatcher->future();
}

void RepoView::pull(MergeFlags flags, const git::Remote &rmt, bool tags,
                    bool prune) {
  if (mWatcher) {
    // Queue pull.
    connect(mWatcher, &QFutureWatcher<git::Result>::finished, mWatcher,
            [this, flags, rmt, tags] { pull(flags, rmt, tags); });

    return;
  }

  // Use default remote for fetch.
  git::Branch head = mRepo.head();
  git::Remote remote = rmt.isValid() ? rmt : mRepo.defaultRemote();

  QString headName = head.isValid() ? head.name() : tr("<i>no branch</i>");
  QString name = remote.isValid() ? remote.name() : tr("<i>no remote</i>");
  QString text = tr("%1 from %2").arg(headName, name);
  LogEntry *entry = addLogEntry(text, tr("Pull"));

  // Read submodule setting.
  QStringList *submodules = nullptr;
  Settings *settings = Settings::instance();
  bool enable =
      settings->value(Setting::Id::UpdateSubmodulesAfterPullAndClone).toBool();
  if (mRepo.appConfig().value<bool>("autoupdate.enable", enable))
    submodules = new QStringList;

  QFutureWatcher<git::Result> *watcher = new QFutureWatcher<git::Result>(this);
  connect(watcher, &QFutureWatcher<git::Result>::finished, watcher,
          [this, flags, entry, watcher, submodules] {
            // Copy submodule names.
            QStringList names;
            if (submodules) {
              names = *submodules;
              delete submodules;
            }

            watcher->deleteLater();
            if (!watcher->result())
              return;

            // Create callback to update submodules.
            std::function<void()> callback;
            if (!names.isEmpty()) {
              callback = [this, entry, names] {
                QList<git::Submodule> modules;
                for (const QString &name : names)
                  modules.append(mRepo.lookupSubmodule(name));
                updateSubmodules(modules, true, false, false, entry);
              };
            }

            // Merge the upstream of the HEAD branch.
            MergeFlags mf = flags;
            if (flags == Default) {
              // Read pull.rebase from config.
              git::Config config = mRepo.gitConfig();
              bool rebase = config.value<bool>("pull.rebase");

              // Read branch.<name>.rebase from config.
              if (git::Branch head = mRepo.head()) {
                QString key = QString("branch.%1.rebase").arg(head.name());
                rebase = config.value<bool>(key, rebase);
              }

              mf = rebase ? Rebase : Merge;
            }

            merge(mf, git::Reference(), git::AnnotatedCommit(), entry,
                  callback);
          });

  watcher->setFuture(fetch(remote, tags, true, entry, submodules, prune));
  if (watcher->isCanceled()) {
    delete watcher;
    delete submodules;
  }
}

void RepoView::pullBranch(const git::Branch &branch) {
  if (branch.isHead()) {
    pull();
    return;
  }

  if (mWatcher) {
    // Queue pull.
    connect(mWatcher, &QFutureWatcher<git::Result>::finished, mWatcher,
            [this, branch] { pullBranch(branch); });

    return;
  }

  git::Remote remote = branch.remote();
  QString name = remote.isValid() ? remote.name() : tr("<i>no remote</i>");
  QString text = tr("%1 from %2").arg(branch.name(), name);
  LogEntry *entry = addLogEntry(text, tr("Pull"));

  if (!branch.upstream().isValid()) {
    QString msg = tr("The branch '%1' has no upstream branch.");
    entry->addEntry(LogEntry::Error, msg.arg(branch.name()));
    return;
  }

  // Fast-forward the branch without checking it out, like
  // 'git fetch origin main:main'.
  QString qualifiedName = branch.qualifiedName();
  QFutureWatcher<git::Result> *watcher = new QFutureWatcher<git::Result>(this);
  connect(watcher, &QFutureWatcher<git::Result>::finished, watcher,
          [this, entry, watcher, qualifiedName] {
            watcher->deleteLater();
            if (!watcher->result())
              return;

            git::Branch local = mRepo.lookupRef(qualifiedName);
            git::Branch upstream = local.upstream();
            git::Commit commit = local.target();
            git::Commit target = upstream.target();
            if (!commit.isValid() || !target.isValid()) {
              error(entry, tr("fast-forward"), local.name());
              return;
            }

            git::Commit base = mRepo.mergeBase(commit, target);
            if (base.isValid() && base.id() == target.id()) {
              entry->addEntry(tr("Already up-to-date."));
              return;
            }

            if (!base.isValid() || base.id() != commit.id()) {
              QString msg = tr("Unable to fast-forward. Check out '%1' to "
                               "merge or rebase it.");
              entry->addEntry(LogEntry::Error, msg.arg(local.name()));
              return;
            }

            if (!local.setTarget(target, "pull: fast-forward").isValid())
              error(entry, tr("fast-forward"), local.name());
          });

  watcher->setFuture(fetch(remote, false, true, entry, nullptr, false));
  if (watcher->isCanceled())
    delete watcher;
}

void RepoView::merge(MergeFlags flags, const git::Reference &ref,
                     const git::AnnotatedCommit &commit, LogEntry *parent,
                     const std::function<void()> &callback) {
  DebugRefresh("");
  git::Reference head = mRepo.head();

  git::AnnotatedCommit upstream;
  QString upstreamName = tr("<i>no upstream</i>");
  if (commit.isValid()) {
    upstream = commit;
    upstreamName = commit.commit().link();
  } else if (ref.isValid()) {
    upstream = ref.annotatedCommit();
    upstreamName = ref.name();
  } else if (head.isValid() && head.isBranch()) {
    git::Branch headBranch = head;
    upstream = headBranch.annotatedCommitFromFetchHead();
    git::Branch up = headBranch.upstream();
    if (up.isValid())
      upstreamName = up.name();
  }

  int analysis =
      upstream.isValid() ? upstream.analysis() : GIT_MERGE_ANALYSIS_NONE;
  bool ff = (analysis & GIT_MERGE_ANALYSIS_FASTFORWARD);
  bool noff = (flags & NoFastForward);
  bool ffonly = (flags & FastForward);
  bool squashflag = (flags & Squash);

  // Write log entry.
  QString title = tr("Merge");
  QString textFmt = tr("%1 into %2");
  if ((ffonly || (!noff && ff)) && !squashflag) {
    title = tr("Fast-forward");
    textFmt = tr("%2 to %1");
  } else if (flags & Rebase) {
    title = tr("Rebase");
    textFmt = tr("%2 on %1");
  }

  QString headName = head.isValid() ? head.name() : tr("<i>no branch</i>");
  QString text = textFmt.arg(upstreamName, headName);
  LogEntry *entry = addLogEntry(text, title, parent);

  // Empty repository.
  if (!head.isValid()) {
    entry->addEntry(LogEntry::Error, tr("The repository is empty."));
    return;
  }

  // git refuses to merge again before the merge is concluded, and a
  // fast-forward would move HEAD under it.
  if (mRepo.state() != GIT_REPOSITORY_STATE_NONE) {
    entry->addEntry(LogEntry::Error,
                    tr("Finish or abort the current merge, rebase, "
                       "cherry-pick or revert first."));
    return;
  }

  // Validate inputs.
  if (!upstream.isValid()) {
    entry->addEntry(
        LogEntry::Error,
        tr("The current branch '%1' has no upstream branch.").arg(headName));
    return;
  }

  // Choose strategy.
  if (analysis & GIT_MERGE_ANALYSIS_UP_TO_DATE) {
    entry->addEntry(tr("Already up-to-date."));
    return;
  }

  if (!ff && ffonly && !squashflag) {
    entry->addEntry(LogEntry::Error, tr("Unable to fast-forward."));
    return;
  }

  if (ff && !noff && !squashflag) {
    fastForward(ref, upstream, entry, callback);
    return;
  }

  // FIXME: Handle unborn?
  if (!(analysis & GIT_MERGE_ANALYSIS_NORMAL))
    return;

  if (flags & Rebase) {
    rebase(upstream, entry);
    return;
  }

  if (squashflag) {
    squash(upstream, entry);
    return;
  }

  merge(flags, upstream, entry, callback);
}

void RepoView::fastForward(const git::Reference &ref,
                           const git::AnnotatedCommit &upstream,
                           LogEntry *parent,
                           const std::function<void()> &callback) {
  git::Reference head = mRepo.head();
  Q_ASSERT(head.isValid());

  git::Commit commit = upstream.commit();
  CheckoutCallbacks callbacks(parent, GIT_CHECKOUT_NOTIFY_UPDATED);
  if (!mRepo.checkout(commit, &callbacks)) {
    LogEntry *err = error(parent, tr("fast-forward"), head.name());
    for (const QString &path : callbacks.conflicts())
      err->addEntry(LogEntry::File, path)->setStatus('!');

    QUrlQuery query;
    if (ref.isValid())
      query.addQueryItem("ref", ref.qualifiedName());

    QUrl url("action:fast-forward");
    url.setQuery(query);

    // Add stash hint.
    QString stash =
        tr("You may be able to reconcile your changes with the conflicting "
           "files by <a href='action:stash'>stashing</a> before you "
           "<a href='%1'>fast-forward</a>. Then "
           "<a href='action:unstash'>unstash</a> to restore your changes.");
    err->addEntry(LogEntry::Hint, stash.arg(url.toString()));

    query.addQueryItem("no-ff", "true");
    url.setPath("merge");
    url.setQuery(query);

    // Add merge hint.
    QString merge =
        tr("If you want to create a new merge commit instead of fast-"
           "forwarding, you can <a href='%1'>merge without fast-forwarding "
           "</a> instead.");
    err->addEntry(LogEntry::Hint, merge.arg(url.toString()));

    return;
  }

  // Point head branch at the new commit.
  if (head.setTarget(commit, "pull: fast-forward").isValid() && callback)
    callback();
}

void RepoView::merge(MergeFlags flags, const git::AnnotatedCommit &upstream,
                     LogEntry *parent, const std::function<void()> &callback) {
  git::Reference head = mRepo.head();
  Q_ASSERT(head.isValid());

  // Try to merge. A big merge writes thousands of files.
  bool merged = false;
  if (!runBusy([&] { merged = mRepo.merge(upstream); }))
    return;

  // git changed the index. libgit2 can't read it on the thread of the merge
  // while this one uses it.
  mRepo.index().read();

  if (!merged) {
    LogEntry *err = error(parent, tr("merge"), head.name());

    // Add stash hint if the failure was because of uncommitted changes.
    QString msg = git::Repository::lastError();
    int kind = git::Repository::lastErrorKind();
    if (kind == GIT_ERROR_MERGE && msg.contains("overwritten by merge")) {
      QString text =
          tr("You may be able to rebase by <a href='action:stash'>stashing</a> "
             "before trying to <a href='action:merge'>merge</a>. Then "
             "<a href='action:unstash'>unstash</a> to restore your changes.");
      err->addEntry(LogEntry::Hint, text);
    }

    return;
  }

  // Check for conflicts.
  if (checkForConflicts(parent, tr("merge")))
    return;

  if (flags & NoCommit) {
    refresh(false);
    return;
  }

  // Read default message.
  QString msg = mRepo.message();
  if (Settings::instance()->prompt(Prompt::Kind::Merge)) {
    // Prompt to edit message.
    bool suspended = suspendLogTimer();
    CommitDialog *dialog = new CommitDialog(msg, Prompt::Kind::Merge, this);
    connect(dialog, &QDialog::rejected, this, [this, parent, suspended] {
      resumeLogTimer(suspended);
      mergeAbort(parent);
    });
    connect(dialog, &QDialog::accepted, this,
            [this, dialog, parent, suspended, callback] {
              resumeLogTimer(suspended);
              if (commit(dialog->message(), parent) && callback)
                callback();
            });

    dialog->open();
    return;
  }

  // Automatically commit with the default message.
  if (commit(msg, parent) && callback)
    callback();
}

void RepoView::mergeAbort(LogEntry *parent) {
  // Make sure that the we're still merging.
  if (mRepo.state() == GIT_REPOSITORY_STATE_NONE)
    return;

  git::Reference head = mRepo.head();
  if (!head.isValid())
    return;

  git::Commit commit = head.target();
  if (!commit.isValid())
    return;

  // git refuses when merged files have unstaged changes, and keeps those of
  // the other files. After a big merge it writes thousands of files back.
  int state = mRepo.state();
  bool reset = false;
  if (!runBusy([&] { reset = commit.resetMerge(); }) || !reset)
    return;

  mRepo.index().read();

  QString text = tr("merge");
  switch (state) {
    case GIT_REPOSITORY_STATE_REVERT:
    case GIT_REPOSITORY_STATE_REVERT_SEQUENCE:
      text = tr("revert");
      break;

    case GIT_REPOSITORY_STATE_CHERRYPICK:
    case GIT_REPOSITORY_STATE_CHERRYPICK_SEQUENCE:
      text = tr("cherry-pick");
      break;

    case GIT_REPOSITORY_STATE_REBASE:
    case GIT_REPOSITORY_STATE_REBASE_INTERACTIVE:
    case GIT_REPOSITORY_STATE_REBASE_MERGE:
      text = tr("rebase");
      break;
  }

  addLogEntry(text, tr("Abort"), parent);
  mDetails->setCommitMessage(QString());
  refresh(false);
}

void RepoView::abortRebase() {
  mRepo.rebaseAbort();
  mRebase = nullptr;
  refresh(false);
}

void RepoView::continueRebase() {
  if (!mRebase) {
    // Rebase operation was started externally so before going on with rebasing,
    // create a log entry
    mRebase = addLogEntry(tr(""), tr("Continue ongoing rebase"));
  }
  if (!checkIdentity(mRebase))
    return;

  mRepo.rebaseContinue(mDetails->commitMessage());
}

void RepoView::rebase(const git::AnnotatedCommit &upstream, LogEntry *parent) {
  git::Branch head = mRepo.head();
  if (!head.isValid()) {
    addLogEntry(tr("Invalid head."), tr("Abort"), parent);
    return;
  }

  mRebase = parent;
  if (!checkIdentity(parent))
    return;

  mRepo.rebase(upstream);
}

void RepoView::rebaseInitError() {
  const git::Branch head = mRepo.head();
  Q_ASSERT(head.isValid());
  LogEntry *err = error(mRebase, tr("rebase"), head.name());
  // Add stash hint if the failure was because of uncommitted changes.
  QString msg = git::Repository::lastError();
  int kind = git::Repository::lastErrorKind();
  if (kind == GIT_ERROR_REBASE && msg.contains("changes exist")) {
    QString text =
        tr("You may be able to rebase by <a href='action:stash'>stashing</a> "
           "before trying to <a href='action:rebase'>rebase</a>. Then "
           "<a href='action:unstash'>unstash</a> to restore your changes.");
    err->addEntry(LogEntry::Hint, text);
  }
  mRebase = nullptr;
}

void RepoView::rebaseCommitInvalid(const git::Rebase rebase) {
  const git::Branch head = mRepo.head();
  error(mRebase, tr("rebase"), head.name());
}

void RepoView::rebaseAboutToRebase(const git::Rebase rebase,
                                   const git::Commit before, int currIndex) {
  QString beforeText = before.link();
  const qulonglong totalOps = static_cast<qulonglong>(rebase.count());
  QString step = tr("%1/%2").arg(currIndex).arg(QString::number(totalOps));
  QString text = tr("%1 - %2").arg(step, beforeText);
  mRebase->addEntry(text, tr("Apply"));
}

void RepoView::rebaseConflict(const git::Rebase rebase) {
  if (mRebase) {
    mRebase->addEntry(tr("Please resolve conflicts before continue"),
                      tr("Conflict"));
    mDetails->setCommitMessage(rebase.commitToRebase()
                                   .message(git::Commit::SubstituteEmoji)
                                   .trimmed());
  }
  refresh(false);
}

void RepoView::rebaseCommitSuccess(const git::Rebase rebase,
                                   const git::Commit before,
                                   const git::Commit after, int currIndex) {
  QString beforeText = before.link();
  const qulonglong totalOps = static_cast<qulonglong>(rebase.count());
  QString step = tr("%1/%2").arg(currIndex).arg(QString::number(totalOps));
  auto *lastEntry = mRebase->lastEntry();
  if (lastEntry) {
    lastEntry->setText(
        (after == before)
            ? tr("%1 - %2 <i>already applied</i>").arg(step, beforeText)
            : tr("%1 - %2 as %3").arg(step, beforeText, msg(after)));
  }

  // Yield to the main event loop.
  // So the status of the rebase is shown
  // Without it, the rebase status will be shown at the end of the
  // rebase when the event loop will be processed
  QCoreApplication::processEvents();
}

void RepoView::rebaseFinished(const git::Rebase rebase) {
  QString text = tr("Rebase finished");
  mRebase->addEntry(text, tr("Rebase"));
  mRebase = nullptr;
}

void RepoView::squash(const git::AnnotatedCommit &upstream, LogEntry *parent) {
  git::Branch head = mRepo.head();
  Q_ASSERT(head.isValid());

  // Try to merge, like merge().
  bool merged = false;
  if (!runBusy([&] { merged = mRepo.merge(upstream); }))
    return;

  mRepo.index().read();

  if (!merged) {
    LogEntry *err = error(parent, tr("squash"), head.name());

    // Add stash hint if the failure was because of uncommitted changes.
    QString msg = git::Repository::lastError();
    int kind = git::Repository::lastErrorKind();
    if (kind == GIT_ERROR_MERGE && msg.contains("overwritten by merge")) {
      QString text =
          tr("You may be able to rebase by <a href='action:stash'>stashing</a> "
             "before trying to <a href='action:merge'>merge</a>. Then "
             "<a href='action:unstash'>unstash</a> to restore your changes.");
      err->addEntry(LogEntry::Hint, text);
    }

    return;
  }

  // Make squash effect.
  mRepo.cleanupState();

  // Check for conflicts.
  checkForConflicts(parent, tr("squash"));
}

void RepoView::revert(const git::Commit &commit) {
  if (!commit.isValid())
    return;

  // git reverts on the current branch, also a commit that isn't on it. That
  // was most likely meant for the branch of the commit: ask first.
  git::Reference head = mRepo.head();
  git::Commit current = head.isValid() ? head.target() : git::Commit();
  auto contains = [this, &commit](const git::Commit &tip) {
    git::Commit base =
        tip.isValid() ? mRepo.mergeBase(tip, commit) : git::Commit();
    return base.isValid() && base.id() == commit.id();
  };

  if (!current.isValid() || contains(current)) {
    revertOnHead(commit);
    return;
  }

  // The branch that is looked at has the commit, usually.
  git::Reference selected = reference();
  QString owner;
  if (selected.isValid() && !selected.isHead() &&
      selected.qualifiedName() != head.qualifiedName() &&
      contains(selected.target()))
    owner = selected.name();

  QString name = head.isLocalBranch() ? head.name() : QString("HEAD");
  QString where = head.isLocalBranch() ? tr("the current branch %1").arg(name)
                                       : tr("the detached HEAD");
  QString id = QString("%1 \"%2\"").arg(commit.shortId(), commit.summary());

  ConfirmDialog *dialog = new ConfirmDialog(this);
  dialog->setAttribute(Qt::WA_DeleteOnClose);
  dialog->setTitle(tr("Revert Commit of Another Branch?"));
  dialog->setText(
      owner.isEmpty()
          ? tr("The commit %1 isn't on %2. Revert it on %2?").arg(id, where)
          : tr("The commit %1 is on %2, not on %3. Revert it on %3?")
                .arg(id, owner, where));
  dialog->setInformativeText(
      owner.isEmpty()
          ? tr("git reverts on the current branch. To revert it on its own "
               "branch, check out that branch first.")
          : tr("git reverts on the current branch. To revert it on %1, check "
               "out %1 first.")
                .arg(owner));
  dialog->setAcceptText(tr("Revert on %1").arg(name));
  dialog->setWarning(true);

  connect(dialog, &QDialog::accepted, this,
          [this, commit] { revertOnHead(commit); });

  dialog->show();
}

void RepoView::revertOnHead(const git::Commit &commit) {
  QString link = commit.link();
  LogEntry *parent = addLogEntry(link, tr("Revert"));
  if (!checkIdentity(parent))
    return;

  // FIXME: Report which files conflicted?
  bool reverted = false;
  if (!runBusy([&] { reverted = commit.revert(); }) || !reverted)
    return;

  // Check for conflicts.
  if (checkForConflicts(parent, tr("revert")))
    return;

  // The revert is a change of the user, like git makes it: they are its
  // author too, now.
  git::Signature committer = mRepo.defaultSignature();

  QString id = commit.id().toString();
  QString summary = commit.summary();
  QString msg = tr("Revert \"%1\"\n\nThis reverts commit %2.").arg(summary, id);
  if (Settings::instance()->prompt(Prompt::Kind::Revert)) {
    // Prompt to edit message.
    bool suspended = suspendLogTimer();
    CommitDialog *dialog = new CommitDialog(msg, Prompt::Kind::Revert, this);
    connect(dialog, &QDialog::rejected, this, [this, parent, suspended] {
      resumeLogTimer(suspended);
      mergeAbort(parent);
    });
    connect(dialog, &QDialog::accepted, this,
            [this, dialog, parent, suspended, committer] {
              resumeLogTimer(suspended);
              this->commit(committer, committer, dialog->message(), parent);
            });

    dialog->open();
    return;
  }

  // Automatically commit with the default message.
  this->commit(committer, committer, msg, parent);
}

void RepoView::cherryPick(const git::Commit &commit) {
  if (!commit.isValid())
    return;

  QString link = commit.link();
  git::Branch head = mRepo.head();
  QString name = head.isValid() ? head.name() : tr("<i>detached HEAD</i>");
  QString text = tr("%1 on %2").arg(link, name);
  LogEntry *parent = addLogEntry(text, tr("Cherry-pick"));
  if (!checkIdentity(parent))
    return;

  // FIXME: Report which files conflicted?
  if (!mRepo.cherryPick(commit)) {
    error(parent, tr("cherry-pick"), link);
    return;
  }

  // Check for conflicts.
  if (checkForConflicts(parent, tr("cherry-pick")))
    return;

  git::Signature committer = mRepo.defaultSignature();

  QString msg = commit.message();
  if (Settings::instance()->prompt(Prompt::Kind::CherryPick)) {
    // Prompt to edit message.
    bool suspended = suspendLogTimer();
    CommitDialog *dialog =
        new CommitDialog(msg, Prompt::Kind::CherryPick, this);
    connect(dialog, &QDialog::rejected, this, [this, parent, suspended] {
      resumeLogTimer(suspended);
      mergeAbort(parent);
    });
    connect(dialog, &QDialog::accepted, this,
            [this, dialog, parent, suspended, commit, committer] {
              resumeLogTimer(suspended);
              this->commit(commit.author(), committer, dialog->message(),
                           parent);
            });

    dialog->open();
    return;
  }

  // Automatically commit with the default message.
  this->commit(commit.author(), committer, msg, parent);
}

void RepoView::promptToForcePush(const git::Remote &remote,
                                 const git::Reference &src) {
  // FIXME: Check if force is really required?

  QString title = tr("Force Push to %1?").arg(remote.name());
  QString text = tr("Are you sure you want to force push?");
  ConfirmDialog *dialog = new ConfirmDialog(this);
  dialog->setAttribute(Qt::WA_DeleteOnClose);
  dialog->setTitle(title);
  dialog->setText(text);
  dialog->setInformativeText(
      tr("The remote will lose any commits that are reachable only from "
         "the overwritten reference. Dropped commits may be unexpectedly "
         "reintroduced by clones that already contain those commits locally."));
  dialog->setAcceptText(tr("Force Push"));
  dialog->setDanger(true);

  connect(dialog, &QDialog::accepted, this,
          [this, remote, src] { push(remote, src, QString(), false, true); });

  dialog->open();
}

void RepoView::push(const git::Remote &rmt, const git::Reference &src,
                    const QString &dst, bool setUpstream, bool force,
                    bool tags) {
  if (mWatcher) {
    // Queue push.
    connect(mWatcher, &QFutureWatcher<git::Result>::finished, mWatcher,
            [this, rmt, src, dst, setUpstream, force, tags] {
              push(rmt, src, dst, setUpstream, force, tags);
            });

    return;
  }

  git::Reference ref = src.isValid() ? src : mRepo.head();
  QString refName = ref.isValid() ? ref.name() : tr("<i>no reference</i>");

  git::Remote remote = rmt.isValid() ? rmt : mRepo.defaultRemote();
  QString name = remote.isValid() ? remote.name() : tr("<i>no remote</i>");

  git::Branch branch = ref;
  git::Branch upstream = branch ? branch.upstream() : git::Branch();

  // Track the remote branch of the same name, like git push -u, when the
  // branch tracks none yet.
  if (!upstream.isValid() && ref.isLocalBranch() &&
      (dst.isEmpty() || dst == ref.name() || dst == ref.qualifiedName()))
    setUpstream = true;

  git::Remote upstreamRemote = upstream ? upstream.remote() : git::Remote();
  if (upstreamRemote && upstreamRemote.name() != remote.name())
    upstream = git::Branch();

  QString title = !force ? tr("Push") : tr("Push (Force)");
  QString text = tr("%1 to %2").arg(refName, name);
  LogEntry *entry = addLogEntry(text, title);

  if (!ref.isValid()) {
    QString text = tr("You are not currently on a branch.");
    LogEntry *err = entry->addEntry(LogEntry::Error, text);
    if (mRepo.isHeadUnborn()) {
      QString hint = tr("Create a commit to add the default '%1' branch.");
      err->addEntry(LogEntry::Hint, hint.arg(mRepo.unbornHeadName()));
    } else {
      QString hint =
          tr("You can <a href='action:checkout'>checkout</a> a branch "
             "then <a href='action:push'>push</a> again, or "
             "<a href='action:push-to'>push to an explicit branch</a>.");
      err->addEntry(LogEntry::Hint, hint);
    }

    return;
  }

  if (!remote.isValid()) {
    QString text = tr("The current branch '%1' has no default remote.");
    LogEntry *err = entry->addEntry(LogEntry::Error, text.arg(refName));
    QString hint1 =
        tr("You may want to <a href='action:add-remote?name=origin'>add a "
           "remote "
           "named 'origin'</a>. Then <a href='action:push?set-upstream=true'>"
           "push and set the current branch's upstream</a> to begin tracking a "
           "remote branch called 'origin/%1'.")
            .arg(refName);
    QString hint2 =
        tr("You can also <a href='action:push-to'>push to an explicit URL</a> "
           "if you don't want to track a remote branch.");
    err->addEntry(LogEntry::Hint, hint1);
    err->addEntry(LogEntry::Hint, hint2);
    return;
  }

  QString unqualifiedName = !dst.isEmpty() ? dst : refName;
  QString remoteBranchName = QString("%1/%2").arg(name, unqualifiedName);
  if (!upstream.isValid() && !setUpstream && !src.isValid()) {
    LogEntry *err = entry->addEntry(
        LogEntry::Error,
        tr("The current branch '%1' has no upstream branch.").arg(refName));
    QString hint1 = tr("To begin tracking a remote branch called '%1', "
                       "<a href='action:push?set-upstream=true'>push and "
                       "set the current branch's upstream</a>.")
                        .arg(remoteBranchName);
    QString hint2 = tr("To push without setting up tracking information, "
                       "<a href='action:push?ref=%1'>push '%2'</a> "
                       "explicitly.")
                        .arg(ref.qualifiedName(), refName);
    err->addEntry(LogEntry::Hint, hint1);
    err->addEntry(LogEntry::Hint, hint2);
    return;
  }

  mWatcher = new QFutureWatcher<git::Result>(this);
  connect(
      mWatcher, &QFutureWatcher<git::Result>::finished, mWatcher,
      [this, src, ref, dst, setUpstream, force, tags, remote, entry,
       remoteBranchName] {
        entry->setBusy(false);

        git::Result result = mWatcher->result();
        if (mCallbacks->isCanceled() && !result) {
          entry->addEntry(LogEntry::Error, tr("Push canceled."));
        } else if (int err = result.error()) {
          QString name = remote.name();
          QString errString = result.errorString();
          LogEntry *errorEntry = error(entry, tr("push to"), name, errString);
          if (err == GIT_ENONFASTFORWARD) {
            if (ref.isTag()) {
              QString hint1 =
                  tr("The tag update may cause the remote to lose commits.");
              QString hint2 =
                  tr("If you want to risk the remote losing commits, you can "
                     "<a href='action:push?ref=%1&to=%2&force=true'>force "
                     "push</a>.");

              errorEntry->addEntry(LogEntry::Hint, hint1);
              errorEntry->addEntry(
                  LogEntry::Warning,
                  hint2.arg(ref.qualifiedName().toHtmlEscaped(),
                            name.toHtmlEscaped()));

            } else {
              QString hint1 =
                  tr("You may want to integrate remote commits first by "
                     "<a href='action:pull'>pulling</a>. Then "
                     "<a href='action:push?to=%1'>push</a> again.")
                      .arg(remote.name());
              QString hint2 =
                  tr("If you really want the remote to lose commits, you may "
                     "be able to <a href='action:push?to=%1&force=true'>force "
                     "push</a>.")
                      .arg(remote.name());
              errorEntry->addEntry(LogEntry::Hint, hint1);
              errorEntry->addEntry(LogEntry::Warning, hint2);

              // Offer to pull or to force push, like GitKraken.
              if (!force) {
                ConfirmDialog *dialog = new ConfirmDialog(this);
                dialog->setAttribute(Qt::WA_DeleteOnClose);
                dialog->setTitle(tr("Push Rejected"));
                dialog->setText(tr("'%1' has commits that '%2' doesn't have.")
                                    .arg(remoteBranchName, ref.name()));
                dialog->setInformativeText(
                    tr("Pull to integrate them, or force push to replace "
                       "them. Force pushing drops the commits of the remote "
                       "branch that aren't in yours."));
                dialog->setAcceptText(tr("Force Push"));
                dialog->setDanger(true);

                git::Branch branch = ref;
                if (branch.isLocalBranch()) {
                  dialog->addButton(tr("Pull (Fast-Forward If Possible)"));
                  connect(dialog, &ConfirmDialog::buttonClicked, this,
                          [this, branch] { pullBranch(branch); });
                }

                connect(dialog, &QDialog::accepted, this,
                        [this, remote, src, dst, setUpstream, tags] {
                          push(remote, src, dst, setUpstream, true, tags);
                        });

                dialog->open();
              }
            }
          }
        } else {
          if (entry->entries().isEmpty())
            entry->addEntry(tr("Everything up-to-date."));

          if (setUpstream) {
            // Reset upstream unconditionally.
            git::Branch upstream =
                mRepo.lookupBranch(remoteBranchName, GIT_BRANCH_REMOTE);
            if (upstream.isValid()) {
              git::Branch head = src.isValid() ? src : mRepo.head();
              head.setUpstream(upstream);
            }
          }
        }

        mWatcher->deleteLater();
        mWatcher = nullptr;
        mCallbacks = nullptr;
      });

  QString url = remote.url();
  mCallbacks = new RemoteCallbacks(RemoteCallbacks::Send, entry, url,
                                   remote.name(), mWatcher, mRepo);
  connect(mCallbacks, &RemoteCallbacks::referenceUpdated, this,
          &RepoView::notifyReferenceUpdated);

  entry->setBusy(true);
  git::Result (git::Remote::*push)(git::Remote::Callbacks *,
                                   const git::Reference &, const QString &,
                                   bool, bool) = &git::Remote::push;
  mWatcher->setFuture(
      QtConcurrent::run(push, remote, mCallbacks, ref, dst, force, tags));
}

bool RepoView::commit(const QString &message, LogEntry *parent, bool force) {
  git::Signature signature = mRepo.defaultSignature();
  return commit(signature, signature, message, parent, force);
}

bool RepoView::commit(const git::Signature &author,
                      const git::Signature &commiter, const QString &message,
                      LogEntry *parent, bool force) {
  // Check for detached head.
  git::Reference head = mRepo.head();
  if (!force && head.isValid() && !head.isLocalBranch()) {
    QString title = tr("Commit?");
    QString text = tr("Are you sure you want to commit on a detached HEAD?");
    ConfirmDialog *dialog = new ConfirmDialog(this);
    dialog->setAttribute(Qt::WA_DeleteOnClose);
    dialog->setTitle(title);
    dialog->setText(text);
    dialog->setInformativeText(
        tr("You are in a detached HEAD state. You can still commit, but the "
           "new commit will not be reachable from any branch. If you want to "
           "commit to an existing branch, checkout the branch first."));
    dialog->setAcceptText(tr("Commit"));

    connect(dialog, &QDialog::accepted, this,
            [this, author, commiter, message, parent] {
              this->commit(author, commiter, message, parent, true);
            });

    dialog->open();
    return false;
  }

  QString text = tr("<i>no commit</i>");
  LogEntry *entry = addLogEntry(text, tr("Commit"), parent);

  // Like git, only commit changes, unless it's a merge.
  if (mRepo.state() == GIT_REPOSITORY_STATE_NONE) {
    git::Commit target = head.isValid() ? head.target() : git::Commit();
    git::Tree tree = mRepo.index().writeTree();
    if (target.isValid() && tree.isValid() && tree == target.tree()) {
      entry->addEntry(LogEntry::Error, tr("Nothing is staged to commit."));
      return false;
    }
  }

  if (!author.isValid() || !commiter.isValid()) {
    checkIdentity(entry);
    return false;
  }

  // Undoing a commit keeps its changes in the index.
  if (!parent && mRepo.state() == GIT_REPOSITORY_STATE_NONE)
    mUndo->setMode(UndoHistory::Soft);

  git::Commit commit = mRepo.commit(author, message);

  if (!commit.isValid()) {
    error(entry, tr("commit"));
    return false;
  }

  // Log commit message.
  entry->setText(msg(commit));

  // Automatically push if enabled.
  bool enable =
      Settings::instance()->value(Setting::Id::PushAfterEachCommit).toBool();
  if (mRepo.appConfig().value<bool>("autopush.enable", enable))
    push(); // FIXME: Check for upstream before pushing?

  return true;
}

bool RepoView::checkIdentity(LogEntry *entry) {
  if (mRepo.defaultSignature().isValid())
    return true;

  if (!entry)
    entry = addLogEntry(tr("<i>no commit</i>"), tr("Commit"));

  LogEntry *error = entry->addEntry(
      LogEntry::Error, tr("The user name and email aren't set. A commit "
                          "records them, so it can't be made without them."));
  error->addEntry(
      LogEntry::Hint,
      tr("Consider setting the user name and email in "
         "<a href='action:config?global=true'>global settings</a>."));
  error->addEntry(
      LogEntry::Hint,
      tr("If you want to limit the name and email settings to this repository, "
         "<a href='action:config'>edit repository settings</a> instead."));
  setLogVisible(true);
  return false;
}

void RepoView::amendCommit() {
  // FIXME: Log errors.
  git::Branch head = mRepo.head();
  if (!head.isValid())
    return;

  git::Commit commit = head.target();
  if (!commit.isValid())
    return;

  promptToAmend(commit);
}

void RepoView::promptToCheckout() {
  git::Reference ref = reference();
  CheckoutDialog *dialog = new CheckoutDialog(mRepo, ref, this);
  connect(dialog, &QDialog::accepted, this,
          [this, dialog] { checkout(dialog->reference(), dialog->detach()); });

  dialog->open();
}

void RepoView::checkout(const git::Commit &commit, const QStringList &paths) {
  QString count = QString::number(paths.size());
  QString name = (paths.size() == 1) ? tr("file") : tr("files");
  QString text = tr("%1 - %2 %3").arg(commit.link(), count, name);
  LogEntry *entry = addLogEntry(text, tr("Checkout"));

  CheckoutCallbacks callbacks(entry, GIT_CHECKOUT_NOTIFY_ALL);
  int strategy = GIT_CHECKOUT_SAFE | GIT_CHECKOUT_DONT_UPDATE_INDEX;
  bool checkedOut = false;
  if (!runBusy([&] {
        checkedOut = mRepo.checkout(commit, &callbacks, paths, strategy);
      }))
    return;

  // List the files with local changes that would be overwritten.
  if (!checkedOut) {
    LogEntry *err = error(entry, tr("checkout"));
    for (const QString &path : callbacks.conflicts())
      err->addEntry(LogEntry::File, path)->setStatus('!');
    return;
  }

  mRefs->select(mRepo.head());
}

void RepoView::checkout(const git::Reference &ref, bool detach) {
  Q_ASSERT(ref.isValid());

  if (!ref.isRemoteBranch()) {
    checkout(ref.target(), ref, detach);
    return;
  }

  // Prompt to create a new local branch instead
  // of checking out a remote tracking branch.
  ConfirmDialog *dialog = new ConfirmDialog(this);
  dialog->setAttribute(Qt::WA_DeleteOnClose);
  dialog->setTitle(tr("Checkout Detached HEAD?"));

  dialog->addButton(tr("Checkout Detached HEAD"));
  connect(dialog, &ConfirmDialog::buttonClicked, this,
          [this, ref, detach] { checkout(ref.target(), ref, detach); });

  QString name = ref.name();
  QString local = name.section('/', 1);
  if (mRepo.lookupBranch(local, GIT_BRANCH_LOCAL)) {
    dialog->setText(
        tr("Checking out remote branch '%1' will result in a detached HEAD "
           "state. Do you want to reset the existing local branch '%2' to "
           "this commit instead?")
            .arg(name, local));

    dialog->setAcceptText(tr("Reset Local Branch"));
    connect(dialog, &QDialog::accepted, this, [this, ref, local] {
      createBranch(local, ref.target(), ref, true, true);
    });
  } else {
    dialog->setText(
        tr("Checking out remote branch '%1' will result in a detached HEAD "
           "state. Do you want to create a new local branch called '%2' to "
           "track it instead?")
            .arg(name, local));
    dialog->setInformativeText(
        tr("Create a local branch to start tracking remote changes and make "
           "new commits. Check out the detached HEAD to temporarily put your "
           "working directory into the state of the remote branch."));

    dialog->setAcceptText(tr("Create Local Branch"));
    connect(dialog, &QDialog::accepted, this, [this, ref, local] {
      createBranch(local, ref.target(), ref, true);
    });
  }

  dialog->open();
}

void RepoView::checkout(const git::Commit &commit, const git::Reference &ref,
                        bool detach) {
  Q_ASSERT(detach || ref.isValid());

  QString name = tr("<i>no commit</i>");
  if (!detach && ref.isValid()) {
    name = ref.name();
  } else if (commit.isValid()) {
    name = commit.link();
  }

  LogEntry *entry = addLogEntry(name, tr("Checkout"));

  // Before the files change, see Repository::setHead().
  if (!detach && ref.isCheckedOutElsewhere()) {
    entry->addEntry(
        LogEntry::Error,
        tr("'%1' is checked out in another worktree.").arg(ref.name()));
    return;
  }

  CheckoutCallbacks callbacks(entry, GIT_CHECKOUT_NOTIFY_DIRTY);
  bool checkedOut = false;
  bool ran = runBusy([&] {
    checkedOut = commit.isValid() && mRepo.checkout(commit, &callbacks) &&
                 (detach ? mRepo.setHeadDetached(commit) : mRepo.setHead(ref));
  });
  if (!ran)
    return;

  if (!checkedOut) {
    LogEntry *err = error(entry, tr("checkout"), name);
    for (const QString &path : callbacks.conflicts())
      err->addEntry(LogEntry::File, path)->setStatus('!');

    if (ref.isValid()) {
      QUrlQuery query;
      query.addQueryItem("ref", ref.qualifiedName());
      if (detach)
        query.addQueryItem("detach", "true");

      // Add stash hint.
      QString text =
          tr("You may be able to reconcile your changes with the conflicting "
             "files by <a href='action:stash'>stashing</a> before you "
             "<a href='action:checkout?%1'>checkout '%2'</a>. Then "
             "<a href='action:unstash'>unstash</a> to restore your changes.");
      err->addEntry(LogEntry::Hint, text.arg(query.toString(), ref.name()));
    }

    return;
  }

  mRefs->select(mRepo.head());
}

void RepoView::promptToCreateBranch(const git::Commit &commit) {
  NewBranchDialog *dialog = new NewBranchDialog(mRepo, commit, this);
  connect(dialog, &QDialog::accepted, this, [this, dialog] {
    createBranch(dialog->name(), dialog->target(), dialog->upstream(),
                 dialog->checkout());
  });

  dialog->open();
}

git::Branch RepoView::createBranch(const QString &name,
                                   const git::Commit &target,
                                   const git::Branch &upstream, bool checkout,
                                   bool force) {
  LogEntry *entry = addLogEntry(name, tr("New Branch"));
  git::Branch branch;
  bool ran = runBusy([&] {
    branch = mRepo.createBranch(name, target, force);

    // Start tracking.
    if (branch.isValid())
      branch.setUpstream(upstream);
  });
  if (!ran)
    return git::Branch();

  if (!branch.isValid()) {
    error(entry, tr("create new branch"), name);
    return git::Branch();
  }

  // Checkout.
  if (checkout)
    this->checkout(branch);

  return branch;
}

void RepoView::promptToDeleteBranch(const git::Reference &ref) {
  DeleteBranchDialog *dialog = new DeleteBranchDialog(ref, this);
  dialog->setAttribute(Qt::WA_DeleteOnClose);
  dialog->open();
}

void RepoView::promptToDeleteRemoteBranch(const git::Reference &ref) {
  Q_ASSERT(ref.isRemoteBranch());
  git::Remote remote = git::Branch(ref).remote();
  if (!remote.isValid())
    return;

  // origin/feature/x is feature/x on origin.
  QString name = ref.name().mid(remote.name().length() + 1);

  ConfirmDialog *dialog = new ConfirmDialog(this);
  dialog->setAttribute(Qt::WA_DeleteOnClose);
  dialog->setTitle(tr("Delete Remote Branch?"));
  dialog->setText(tr("Are you sure you want to delete branch '%1' from '%2'?")
                      .arg(name, remote.name()));
  dialog->setInformativeText(
      tr("The branch is deleted on the remote, for everyone who uses it."));
  dialog->setAcceptText(tr("Delete"));
  dialog->setDanger(true);
  connect(dialog, &QDialog::accepted, this, [this, remote, name] {
    deleteRemoteBranch(remote, QString("refs/heads/%1").arg(name));
  });

  dialog->open();
}

void RepoView::deleteRemoteBranch(const git::Remote &remote,
                                  const QString &branch) {
  QString name = branch.section('/', 2);
  QString remoteName = remote.name();
  QString text = tr("delete '%1' from '%2'").arg(name, remoteName);
  LogEntry *entry = addLogEntry(text, tr("Push"));
  QFutureWatcher<git::Result> *watcher = new QFutureWatcher<git::Result>(this);
  RemoteCallbacks *callbacks = new RemoteCallbacks(
      RemoteCallbacks::Send, entry, remote.url(), remoteName, watcher, mRepo);
  connect(callbacks, &RemoteCallbacks::referenceUpdated, this,
          &RepoView::notifyReferenceUpdated);

  entry->setBusy(true);
  QStringList refspecs(QString(":%1").arg(branch));
  git::Result (git::Remote::*push)(git::Remote::Callbacks *,
                                   const QStringList &) = &git::Remote::push;
  watcher->setFuture(QtConcurrent::run(push, remote, callbacks, refspecs));

  connect(watcher, &QFutureWatcher<git::Result>::finished, watcher,
          [entry, watcher, callbacks, remoteName] {
            entry->setBusy(false);
            git::Result result = watcher->result();
            if (callbacks->isCanceled()) {
              entry->addEntry(LogEntry::Error, tr("Push canceled."));
            } else if (!result) {
              QString err = result.errorString();
              QString fmt = tr("Unable to push to %1 - %2");
              entry->addEntry(LogEntry::Error, fmt.arg(remoteName, err));
            }

            watcher->deleteLater();
          });
}

void RepoView::promptToRenameBranch(const git::Branch &branch) {
  Q_ASSERT(branch.isValid() && branch.isLocalBranch());
  RenameBranchDialog *dialog = new RenameBranchDialog(mRepo, branch, this);
  // The dialog contains the code which performs the rename
  dialog->open();
}

void RepoView::promptToStash(const QStringList &files) {
  // Prompt to edit stash commit message.
  if (!Settings::instance()->prompt(Prompt::Kind::Stash)) {
    stash(QString(), files);
    return;
  }

  // Reproduce default commit message.
  git::Reference head = mRepo.head();
  git::Commit commit = head.target();
  QString id = commit.shortId();
  QString ref = head.isBranch() ? head.name() : tr("(no branch)");
  QString msg = tr("WIP on %1: %2 %3").arg(ref, id, commit.summary());
  CommitDialog *dialog = new CommitDialog(msg, Prompt::Kind::Stash, this);
  connect(dialog, &QDialog::accepted, this, [this, msg, dialog, files] {
    QString userMsg = dialog->message();
    stash(msg != userMsg ? userMsg : QString(), files);
  });

  dialog->open();
}

void RepoView::stash(const QString &message, const QStringList &files) {
  QString text = tr("<i>working directory</i>");
  if (!files.isEmpty())
    text = (files.size() == 1) ? files.first().toHtmlEscaped()
                               : tr("%1 files").arg(files.size());
  LogEntry *entry = addLogEntry(text, tr("Stash"));

  // The setting is about files that weren't chosen.
  bool untracked =
      !files.isEmpty() ||
      Settings::instance()->value(Setting::Id::StashUntracked).toBool();

  git::Commit commit;
  if (!runBusy([&] { commit = mRepo.stash(message, untracked, files); }) ||
      !commit.isValid())
    return;

  entry->setText(msg(commit));
  refresh(false);
}

void RepoView::applyStash(int index) {
  QList<git::Commit> stashes = mRepo.stashes();
  Q_ASSERT(index >= 0 && index < stashes.size());

  git::Commit commit = stashes.at(index);
  addLogEntry(msg(commit), tr("Apply Stash"));
  if (!runBusy([&] { mRepo.applyStash(index); }))
    return;

  refresh(false);
}

void RepoView::dropStash(int index) {
  QList<git::Commit> stashes = mRepo.stashes();
  Q_ASSERT(index >= 0 && index < stashes.size());

  git::Commit commit = stashes.at(index);
  addLogEntry(msg(commit), tr("Drop Stash"));
  if (!runBusy([&] { mRepo.dropStash(index); }))
    return;

  if (mRepo.stashes().size() == 0) {
    // switch back to head when there are no stashes left
    mCommits->setReference(mRepo.head());
  } else {
    mCommits->setReference(mRepo.stashRef());
  }
}

void RepoView::popStash(int index) {
  QList<git::Commit> stashes = mRepo.stashes();
  Q_ASSERT(index >= 0 && index < stashes.size());

  git::Commit commit = stashes.at(index);
  addLogEntry(msg(commit), tr("Pop Stash"));
  // A conflict applies the stash too, and keeps it.
  if (!runBusy([&] { mRepo.popStash(index); }))
    return;

  // switch back to head
  selectReference(mRepo.head());
  selectFirstCommit();
}

void RepoView::promptToAddTag(const git::Commit &commit) {
  TagDialog *dialog =
      new TagDialog(mRepo, commit.shortId(), mRepo.defaultRemote(), this);

  connect(dialog, &TagDialog::accepted, this, [this, commit, dialog] {
    bool force = dialog->force();
    QString name = dialog->name();
    QString msg = dialog->message();
    QString link = commit.link();
    LogEntry *entry = addLogEntry(link, tr("Tag"));
    git::TagRef tag = mRepo.createTag(commit, name, msg, force);

    git::Remote remote = dialog->remote();
    if (tag.isValid())
      entry->setText(tr("%1 as %2").arg(link, tag.name()));
    if (!tag.isValid())
      error(entry, tr("tag"), link);
    else if (remote.isValid())
      push(remote, tag);
  });

  dialog->open();
}

void RepoView::promptToDeleteTag(const git::Reference &ref) {
  DeleteTagDialog *dialog = new DeleteTagDialog(ref, this);
  dialog->setAttribute(Qt::WA_DeleteOnClose);
  dialog->open();
}

void RepoView::promptToAmend(const git::Commit &commit) {
  auto *d = new AmendDialog(commit.author(), commit.committer(),
                            commit.message(), this);
  d->setAttribute(Qt::WA_DeleteOnClose);
  connect(d, &QDialog::accepted, [this, d, commit]() {
    auto info = d->getInfo();

    git::Signature author = getSignature(info.authorInfo);
    git::Signature committer = getSignature(info.committerInfo);

    amend(commit, author, committer, info.commitMessage);
  });

  d->show();
}

void RepoView::amend(const git::Commit &commit, const git::Signature &author,
                     const git::Signature &committer,
                     const QString &commitMessage) {
  git::Reference head = mRepo.head();
  Q_ASSERT(head.isValid());

  QString title = tr("Amend");
  LogEntry *entry =
      addLogEntry(tr("Amending commit %1").arg(commit.link()), title);
  mUndo->setMode(UndoHistory::Soft);

  if (!mRepo.amend(commit, author, committer, commitMessage)) {
    error(entry, tr("amend"), head.name());
  } else {
    head = mRepo.head();
    Q_ASSERT(head.isValid());

    entry->setText(
        tr("%1 to %2", "update ref").arg(head.name(), head.target().link()));
  }
}

bool RepoView::canReword(const git::Commit &commit) const {
  git::Branch head = mRepo.head();
  if (!commit.isValid() || !head.isValid() || !head.isLocalBranch() ||
      mRepo.state() != GIT_REPOSITORY_STATE_NONE)
    return false;

  git::Commit tip = head.target();
  return commit.id() == tip.id() ||
         !git::Rewrite(mRepo).line(commit, tip).isEmpty();
}

bool RepoView::reword(const git::Commit &commit, const QString &message) {
  git::Branch head = mRepo.head();
  QString branch = head.isValid() ? head.name() : QString();
  LogEntry *entry = addLogEntry(
      tr("Changing the message of %1").arg(commit.link()), tr("Reword"));
  auto fail = [this, entry](const QString &error) {
    entry->addEntry(LogEntry::Error, error);
    setLogVisible(true);
    return false;
  };

  // End the message with a newline, like git does.
  QString text = message.trimmed();
  if (text.isEmpty())
    return fail(tr("The message is empty."));
  text += '\n';

  if (mRepo.state() != GIT_REPOSITORY_STATE_NONE)
    return fail(tr("Finish or abort the current merge or rebase first."));

  if (!head.isValid() || !head.isLocalBranch())
    return fail(tr("You are not currently on a branch."));

  if (!checkIdentity(entry))
    return false;

  // The files don't change, so neither do the index and the working
  // directory when it's undone.
  mUndo->setMode(UndoHistory::Soft);

  git::Commit tip = head.target();
  git::Signature committer = mRepo.defaultSignature();

  git::Commit reworded;
  if (commit.id() == tip.id()) {
    // Keep the author and its date, and the staged changes staged.
    if (!commit.amend(commit.author(), committer, text, false)) {
      error(entry, tr("reword"), branch);
      return false;
    }

    reworded = mRepo.head().target();
    tip = reworded;
  } else {
    git::Rewrite rewrite(mRepo);
    int after = rewrite.line(commit, tip).size() - 1;
    git::Commit result = rewrite.reword(commit, tip, text, committer);
    if (!result.isValid())
      return fail(rewrite.error());

    // The files are the same, so the branch moves without a checkout. It
    // fails when the branch moved since 'tip' was read.
    QString msg = QString("reword: %1").arg(commit.shortId());
    if (!head.setTarget(result, msg).isValid()) {
      error(entry, tr("reword"), branch);
      return false;
    }

    // Each commit after it was rewritten once.
    reworded = result;
    for (int i = 0; i < after && reworded.isValid(); ++i)
      reworded = reworded.parents().value(0);
    tip = result;
  }

  entry->addEntry(tr("%1 is now at %2").arg(branch, tip.link()));
  if (reworded.isValid())
    mCommits->selectAfterReset(reworded);
  return true;
}

void RepoView::promptToReset(const git::Commit &commit, git_reset_t type) {
  git::Branch head = mRepo.head();
  if (!head.isValid()) {
    QString title = tr("Reset");
    LogEntry *entry = addLogEntry(tr("<i>no branch</i>"), title);
    entry->addEntry(LogEntry::Error, tr("You are not currently on a branch."));
    return;
  }

  QString id = commit.shortId();
  QString title = tr("Reset");
  switch (type) {
    case GIT_RESET_SOFT:
      title += " Soft";
      break;
    case GIT_RESET_MIXED:
      title += " Mixed";
      break;
    case GIT_RESET_HARD:
      title += " Hard";
      break;
  }
  title += "?";

  QString text =
      tr("Are you sure you want to reset '%1' to '%2'?").arg(head.name(), id);
  ConfirmDialog *dialog = new ConfirmDialog(this);
  dialog->setAttribute(Qt::WA_DeleteOnClose);
  dialog->setTitle(title);
  dialog->setText(text);
  dialog->setDanger(type == GIT_RESET_HARD);

  QString info;
  if (head.target() != commit)
    info = tr("<p>Some commits may become unreachable "
              "from the current branch.</p>");

  // Add warnings about destructive changes and resetting past upstream.
  git::Branch upstream = head.upstream();
  if (type == GIT_RESET_HARD && isWorkingDirectoryDirty()) {
    info += tr("<p>Resetting will cause you to lose uncommitted changes. "
               "Untracked and ignored files will not be affected.</p>");
  } else if (upstream.isValid() && !head.difference(upstream)) {
    info +=
        tr("<p>Your branch appears to be up-to-date with its upstream branch. "
           "Resetting may cause your branch history to diverge from the "
           "remote branch history.</p>");
  }

  dialog->setInformativeText(info);

  dialog->setAcceptText(tr("Reset"));
  connect(dialog, &QDialog::accepted, this,
          [this, commit, type] { reset(commit, type); });

  dialog->open();
}

void RepoView::reset(const git::Commit &commit, git_reset_t type,
                     const git::Commit &commitToAmend) {
  git::Reference head = mRepo.head();
  Q_ASSERT(head.isValid());

  QString title = commitToAmend ? tr("Amend") : tr("Reset");
  QString text = tr("%1 to %2").arg(head.name(), commit.link());
  LogEntry *entry = addLogEntry(text, title);
  if (type == GIT_RESET_SOFT) {
    mUndo->setMode(UndoHistory::Soft);
  } else if (type == GIT_RESET_MIXED) {
    mUndo->setMode(UndoHistory::Mixed);
  }

  bool reset = false;
  if (!runBusy([&] { reset = commit.reset(type, false); }))
    return;

  if (reset)
    mRepo.index().read();
  else
    error(entry, commitToAmend ? tr("amend") : tr("reset"), head.name());

  updateSubmodules(mRepo.submodules(), true, false,
                   (type == GIT_RESET_HARD) ? true : false, entry,
                   type == git_reset_t::GIT_RESET_HARD);
  if (mRepo.submodules().isEmpty())
    refresh(type == git_reset_t::GIT_RESET_HARD);
}

void RepoView::resetSubmodules(const QList<git::Submodule> &submodules,
                               bool recursive, git_reset_t type,
                               LogEntry *parent) {
  if (mWatcher) {
    // Queue update. synchrone
    connect(mWatcher, &QFutureWatcher<git::Result>::finished, mWatcher,
            [this, submodules, recursive, type, parent] {
              resetSubmodules(submodules, recursive, type, parent);
            });

    return;
  }

  QList<git::Submodule> modules =
      !submodules.isEmpty() ? submodules : mRepo.submodules();
  if (modules.isEmpty())
    return;

  if (type == GIT_RESET_HARD) {
    // Start updating asynchronously.
    QList<SubmoduleInfo> infos = submoduleResetInfoList(mRepo, modules, parent);
    resetSubmodulesAsync(infos, recursive, type);
  }
}

/*!
 * \brief RepoView::resetSubmodulesAsync
 *
 * \param submodules
 * \param recursive
 * \param type
 * \param parent
 */
void RepoView::resetSubmodulesAsync(const QList<SubmoduleInfo> &submodules,
                                    bool recursive, git_reset_t type) {
  if (submodules.isEmpty()) {
    refresh(true);
    return;
  }

  // Remove first submodule from the list.
  QList<SubmoduleInfo> tail = submodules;
  SubmoduleInfo info = tail.takeFirst();
  git::Submodule submodule = info.submodule;
  LogEntry *entry = info.entry->addEntry(submodule.name(), tr("Reset"));

  mWatcher = new QFutureWatcher<git::Result>(this);
  connect(mWatcher, &QFutureWatcher<git::Result>::finished, mWatcher,
          [this, recursive, tail, type, info, entry] {
            entry->setBusy(false);

            git::Result result = mWatcher->result();
            if (mCallbacks->isCanceled()) {
              entry->addEntry(LogEntry::Error, tr("Reset canceled."));
            } else if (!result) {
              QString name = info.submodule.name();
              error(entry, tr("update submodule"), name, result.errorString());
            }

            mWatcher->deleteLater();
            mWatcher = nullptr;
            mCallbacks = nullptr;

            // Build list of submodules recursively.
            QList<SubmoduleInfo> prefix;
            if (recursive) {
              if (git::Repository repo = info.submodule.open()) {
                QList<git::Submodule> submodules = repo.submodules();
                if (!submodules.isEmpty())
                  prefix = submoduleResetInfoList(repo, submodules, entry);
              }
            }

            // Restart with smaller list.
            resetSubmodulesAsync(prefix + tail, recursive, type);
          });

  QString url = submodule.url();
  git::Repository repo = submodule.open();
  mCallbacks = new RemoteCallbacks(RemoteCallbacks::Receive, entry, url,
                                   QString(), mWatcher, repo);

  entry->setBusy(true);
  mWatcher->setFuture(QtConcurrent::run(&git::Submodule::update, submodule,
                                        mCallbacks, false, true));
}

/*!
 * \brief RepoView::submoduleResetInfoList
 * Return a list of Submodules which should be resetted
 * Additionally create the log message
 * \param repo
 * \param submodules
 * \param init
 * \param parent
 * \return
 */
QList<RepoView::SubmoduleInfo>
RepoView::submoduleResetInfoList(const git::Repository &repo,
                                 const QList<git::Submodule> &submodules,
                                 LogEntry *parent) {
  // Only reset modified submodules
  QList<git::Submodule> modules;
  for (const git::Submodule &submodule : submodules) {
    int status = repo.submoduleStatus(submodule.name());

    if (status & (GIT_SUBMODULE_STATUS_WD_MODIFIED |
                  GIT_SUBMODULE_STATUS_WD_WD_MODIFIED |
                  GIT_SUBMODULE_STATUS_WD_INDEX_MODIFIED))
      modules.append(submodule);
  }

  QString text =
      tr("%1 of %2 submodules").arg(modules.size()).arg(submodules.size());
  LogEntry *entry = addLogEntry(text, tr("Reset"), parent);

  if (modules.isEmpty())
    entry->addEntry(tr("Untouched"));

  QList<SubmoduleInfo> list;
  for (const git::Submodule &module : modules)
    list.append({module, repo, entry});
  return list;
}

void RepoView::updateSubmodules(const QList<git::Submodule> &submodules,
                                bool recursive, bool init, bool checkout_force,
                                LogEntry *parent, bool restoreSelection) {
  if (mWatcher) {
    // Queue update. synchrone
    connect(mWatcher, &QFutureWatcher<git::Result>::finished, mWatcher,
            [this, submodules, recursive, init, checkout_force, parent] {
              updateSubmodules(submodules, recursive, init, checkout_force,
                               parent);
            });

    return;
  }

  if (submodules.isEmpty())
    return;

  // Start updating asynchronously.
  QList<SubmoduleInfo> infos =
      submoduleUpdateInfoList(mRepo, submodules, init, checkout_force, parent);
  updateSubmodulesAsync(infos, recursive, init, checkout_force,
                        restoreSelection);
}

/*!
 * \brief RepoView::submoduleUpdateInfoList
 * Return a list of Submodules which should be updated
 * Additionally create the log message
 * \param repo
 * \param submodules
 * \param init
 * \param parent
 * \return
 */
QList<RepoView::SubmoduleInfo> RepoView::submoduleUpdateInfoList(
    const git::Repository &repo, const QList<git::Submodule> &submodules,
    bool init, bool checkout_force, LogEntry *parent) {
  // Gather list of submodules.
  QList<git::Submodule> modules;
  for (const git::Submodule &submodule : submodules) {
    // FIXME: Add hint to init the submodule?
    if (!init && !submodule.isInitialized())
      continue;

    if (!checkout_force &&
        submodule.workdirId() == submodule.headId()) // indexId == headId?
      continue;

    modules.append(submodule);
  }

  QString text =
      tr("%1 of %2 submodules").arg(modules.size()).arg(submodules.size());
  LogEntry *entry = addLogEntry(text, tr("Update"), parent);

  if (modules.isEmpty())
    entry->addEntry(tr("Already up-to-date."));

  QList<SubmoduleInfo> list;
  for (const git::Submodule &module : modules)
    list.append({module, repo, entry});
  return list;
}

void RepoView::updateSubmodulesAsync(const QList<SubmoduleInfo> &submodules,
                                     bool recursive, bool init,
                                     bool checkout_force,
                                     bool restoreSelection) {
  if (submodules.isEmpty()) {
    refresh(restoreSelection);
    return;
  }

  // Remove first submodule from the list.
  QList<SubmoduleInfo> tail = submodules;
  SubmoduleInfo info = tail.takeFirst();
  git::Submodule submodule = info.submodule;
  LogEntry *entry = info.entry->addEntry(submodule.name(), tr("Update"));

  mWatcher = new QFutureWatcher<git::Result>(this);
  connect(mWatcher, &QFutureWatcher<git::Result>::finished, mWatcher,
          [this, init, recursive, checkout_force, tail, info, entry,
           restoreSelection] {
            entry->setBusy(false);

            git::Result result = mWatcher->result();
            if (mCallbacks->isCanceled()) {
              entry->addEntry(LogEntry::Error, tr("Fetch canceled."));
            } else if (!result) {
              QString name = info.submodule.name();
              error(entry, tr("update submodule"), name, result.errorString());
            }

            mWatcher->deleteLater();
            mWatcher = nullptr;
            mCallbacks = nullptr;

            // Build list of submodules recursively.
            QList<SubmoduleInfo> prefix;
            if (recursive) {
              if (git::Repository repo = info.submodule.open()) {
                QList<git::Submodule> submodules = repo.submodules();
                if (!submodules.isEmpty())
                  prefix = submoduleUpdateInfoList(repo, submodules, init,
                                                   checkout_force, entry);
              }
            }

            // Restart with smaller list.
            updateSubmodulesAsync(prefix + tail, recursive, init,
                                  checkout_force, restoreSelection);
          });

  QString url = submodule.url();
  git::Repository repo = submodule.open();
  mCallbacks = new RemoteCallbacks(RemoteCallbacks::Receive, entry, url,
                                   QString(), mWatcher, repo);

  entry->setBusy(true);
  mWatcher->setFuture(QtConcurrent::run(&git::Submodule::update, submodule,
                                        mCallbacks, init, checkout_force));
}

bool RepoView::openSubmodule(const git::Submodule &submodule) {
  if (!submodule.isValid())
    return false;

  git::Repository repo = submodule.open();
  if (!repo.isValid()) {
    // Warn about trying to open a submodule that hasn't been inited.
    QString title = tr("Invalid Submodule Repository");
    QString text =
        tr("The submodule '%1' doesn't have a valid repository. You may need "
           "to init and/or update the submodule to check out a repository.");
    ConfirmDialog *dialog =
        ConfirmDialog::information(this, title, text.arg(submodule.name()));
    dialog->setDanger(true);
    dialog->open();
    return false;
  }

  if (Settings::instance()->value(Setting::Id::OpenSubmodulesInTabs).toBool())
    return static_cast<MainWindow *>(window())->addTab(repo);

  return MainWindow::open(repo);
}

ConfigDialog *RepoView::configureSettings(ConfigDialog::Index index) {
  ConfigDialog *dialog = new ConfigDialog(this, index);
  dialog->open();
  return dialog;
}

void RepoView::openTerminal() {
  QString terminalCmd =
      Settings::instance()->value(Setting::Id::TerminalCommand).toString();

  if (terminalCmd.isEmpty()) {
#if defined(Q_OS_WIN)
    static QString detectedTerminal = nullptr;

    if (detectedTerminal.isNull()) {
      detectedTerminal = "";

      QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
      QString programFilesDir = env.value("PROGRAMFILES");
      QString programFiles32Dir = env.value("PROGRAMFILES(x86)");

      QStringList candidates;

      candidates.append("git-bash");
      if (!programFilesDir.isEmpty())
        candidates.append(programFilesDir + "/Git/git-bash.exe");
      if (!programFiles32Dir.isEmpty())
        candidates.append(programFiles32Dir + "/Git/git-bash.exe");
      if (!programFilesDir.isEmpty())
        candidates.append(programFilesDir + "/Git/bin/bash.exe");
      if (!programFiles32Dir.isEmpty())
        candidates.append(programFiles32Dir + "/Git/bin/bash.exe");
      candidates.append("cmd");

      for (QString candidate : candidates) {
        QString exePath;

        if (QDir::isAbsolutePath(candidate)) {
          if (QFile::exists(candidate))
            exePath = candidate;

        } else {
          exePath = QStandardPaths::findExecutable(candidate);
        }

        if (!exePath.isEmpty()) {
          detectedTerminal =
              '"' + QDir::toNativeSeparators(exePath.replace("\"", "\"\"")) +
              '"';
          break;
        }
      }
    }

    terminalCmd = detectedTerminal;

#elif defined(Q_OS_MACOS)
    static QString detectedTerminal = nullptr;
    static const char *candidates[] = {"com.googlecode.iterm2",
                                       "com.apple.Terminal", nullptr};

    if (detectedTerminal.isNull()) {
      detectedTerminal = "";

      for (const char **candidate = candidates; *candidate; ++candidate) {
        int res = QProcess::execute(
            "osascript", {"-e", QString("tell application \"Finder\" to get "
                                        "application file id \"%1\"")
                                    .arg(*candidate)});

        if (res == 0) {
          detectedTerminal = QString("open -b %1").arg(*candidate) + " .";
          break;
        }
      }
    }

    terminalCmd = detectedTerminal;

#elif defined(Q_OS_UNIX)
    static QString detectedTerminal = nullptr;
    static const QStringList candidates = {
        "x-terminal-emulator", "xdg-terminal", "i3-sensible-terminal",
        "gnome-terminal",      "konsole",      "xterm",
    };

    if (detectedTerminal.isNull()) {
      detectedTerminal = "";

      for (auto candidate : candidates) {
#if defined(FLATPAK)
        // There is no graphical terminal in the flatpak environment. Use the
        // host terminal
        QProcess process;
        process.start("flatpak-spawn", {"--host", "which", candidate});
        process.waitForFinished(-1); // will wait forever until finished
        if (!process.readAllStandardOutput().isEmpty()) {
          detectedTerminal = candidate;
          break;
        }
#else
        QString exePath = QStandardPaths::findExecutable(candidate);
        if (!exePath.isEmpty()) {
          detectedTerminal =
              '"' + exePath.replace("\\", "\\\\").replace("\"", "\\\"") + '"';
          break;
        }
#endif
      }
    }

    terminalCmd = detectedTerminal;
#endif
  }

  if (terminalCmd.isEmpty()) {
    ConfirmDialog *dialog = ConfirmDialog::information(
        this, tr("No terminal executable found"),
        tr("No terminal executable was found. Please configure "
           "a terminal in the configuration."));
    dialog->addButton(tr("Open Configuration"));
    connect(
        dialog, &ConfirmDialog::buttonClicked, this,
        [] { SettingsDialog::openSharedInstance(); }, Qt::QueuedConnection);
    dialog->open();
    return;
  }

#if defined(Q_OS_WIN)
  // No direct method of QProcess can take a raw command line and a working
  // directory So we call CreateProcessW() directly

  std::unique_ptr<wchar_t[]> cmdBuffer(new wchar_t[terminalCmd.length() + 1]);
  int len = terminalCmd.toWCharArray(cmdBuffer.get());
  cmdBuffer[len] = L'\0';

  STARTUPINFOW startupInfo;
  PROCESS_INFORMATION processInfo;

  ZeroMemory(&startupInfo, sizeof(STARTUPINFOW));
  ZeroMemory(&processInfo, sizeof(PROCESS_INFORMATION));

  bool success = CreateProcessW(
      nullptr, cmdBuffer.get(), nullptr, nullptr, FALSE, CREATE_NEW_CONSOLE,
      nullptr,
      (LPCWSTR)QDir::toNativeSeparators(mRepo.workdir().absolutePath()).utf16(),
      &startupInfo, &processInfo);

  if (!success)
    return;

  CloseHandle(processInfo.hProcess);
  CloseHandle(processInfo.hThread);

#elif defined(Q_OS_UNIX)

  QProcess child;
#if defined(FLATPAK)
  child.setProgram("flatpak-spawn");
  child.setArguments(QStringList() << "--host" << terminalCmd);
#else
  child.setProgram("sh");
  child.setArguments(QStringList() << "-c" << terminalCmd);
#endif
  child.setWorkingDirectory(mRepo.workdir().absolutePath());
  Debug("Execute Terminal: Arguments: " << child.arguments());
  child.startDetached();
#endif
}

void RepoView::openFileManager() {
  ShowTool::openFileManager(mRepo.workdir().absolutePath());
}

void RepoView::ignore(const QString &name) {
  QFile file(mRepo.workdir().filePath(".gitignore"));
  if (!file.open(QFile::Append | QFile::Text))
    return;

  QTextStream(&file) << name << "\n";
  file.close();

  refresh(true);
}

EditorWindow *RepoView::newEditor() {
  EditorWindow *editor = new EditorWindow(repo(), window());
  editor->show();
  return editor;
}

bool RepoView::edit(const QString &path, int line) {
  return openSubmodule(mRepo.lookupSubmodule(path)) || openEditor(path, line);
}

EditorWindow *RepoView::openEditor(const QString &path, int line,
                                   const git::Blob &blob,
                                   const git::Commit &commit) {
  EditorWindow *window = EditorWindow::open(path, blob, commit, mRepo);
  if (!window)
    return nullptr;

  // Show the line.
  FileEditor *editor = window->editor();
  if (line >= 0)
    editor->goToLine(line);

  connect(editor, &FileEditor::linkActivated, this, &RepoView::visitLink);
  connect(editor, &FileEditor::saved, this, [this] {
    // Notify window that the head branch is changed.
    emit mRepo.notifier()->referenceUpdated(mRepo.head());
  });

  // Track this window.
  mTrackedWindows.append(window);
  connect(window, &QObject::destroyed, this,
          [this, window] { mTrackedWindows.removeAll(window); });

  return window;
}

void RepoView::refresh() { refresh(true); }

void RepoView::refresh(bool restoreSelection) {
  // Fake head update.
  if (mRepo.head().isValid()) {
    DebugRefresh("Head name: " << mRepo.head().name());
  } else {
    DebugRefresh("Head invalid");
  }
  DebugRefresh("time: " << QDateTime::currentDateTime()
                        << " Set diff counter: " << counter);
  emit mRepo.notifier()->referenceUpdated(mRepo.head(), restoreSelection);
}

void RepoView::setPathspec(const QString &path) {
  if (path == mPathspec)
    return;

  mPathspec = path;
  emit pathspecChanged(path);

  git::Config config = mRepo.appConfig();
  mCommits->setPathspec(path, config.value<bool>("index.enable", true));
}

QAbstractItemModel *RepoView::pathModel() const { return mPathModel; }

void RepoView::showPathContextMenu(const QString &path, qreal x, qreal y) {
  FileContextMenu menu(this, {path});
  QmlSupport::execMenu(&menu, mapFromPage(x, y));
}

git::Commit RepoView::nextRevision(const QString &path) const {
  QList<git::Commit> commits = mCommits->selectedCommits();
  if (commits.isEmpty())
    return git::Commit();

  git::Reference ref = mRefs->currentReference();
  git::RevWalk walker =
      ref.walker(GIT_SORT_TOPOLOGICAL | GIT_SORT_TIME | GIT_SORT_REVERSE);
  walker.hide(commits.first());
  return walker.next(path);
}

git::Commit RepoView::previousRevision(const QString &path) const {
  // Special case: Working tree to commit
  QList<git::Commit> commits = mCommits->selectedCommits();
  if (commits.isEmpty()) {
    git::Reference ref = mRefs->currentReference();
    if (!ref.isValid())
      return git::Commit();

    git::RevWalk walker = ref.walker(GIT_SORT_TOPOLOGICAL | GIT_SORT_TIME);
    return walker.next(path);
  }

  git::Commit commit = commits.last();
  git::RevWalk walker = commit.walker(GIT_SORT_TOPOLOGICAL | GIT_SORT_TIME);
  walker.next();
  return walker.next(path);
}

void RepoView::selectCommit(const git::Commit &commit, const QString &file) {
  mCommits->selectRange(commit.id().toString(), file, true);
}

RepoView *RepoView::parentView(const QWidget *widget) {
  QWidget *parent = widget->parentWidget();
  if (!parent)
    return nullptr;

  if (RepoView *view = qobject_cast<RepoView *>(parent))
    return view;

  return parentView(parent);
}

void RepoView::closeEvent(QCloseEvent *event) {
  // Try to close tracked windows. Iterate over a copy since closing a
  // window may synchronously remove it from mTrackedWindows.
  const QList<QWidget *> trackedWindows = mTrackedWindows;
  for (QWidget *window : trackedWindows) {
    if (!window->close()) {
      event->ignore();
      return;
    }
  }

  cancelBackgroundTasks();
  QWidget::closeEvent(event);
}

ToolBar *RepoView::toolBar() const {
  return static_cast<MainWindow *>(window())->toolBar();
}

CommitList *RepoView::commitList() const { return mCommits; }

void RepoView::notifyReferenceUpdated(const QString &name) {
  emit mRepo.notifier()->referenceUpdated(mRepo.lookupRef(name));
}

void RepoView::startLogTimer() {
  // Don't start the timer if the log is already visible and the
  // timer isn't running. The log was opened manually by the user.
  if (isLogVisible() && !mLogTimer.isActive())
    return;

  setLogVisible(true);

  // Check the hide setting.
  if (!Settings::instance()->value(Setting::Id::HideLogAutomatically).toBool())
    return;

  resumeLogTimer();
}

bool RepoView::suspendLogTimer() {
  bool active = mLogTimer.isActive();
  mLogTimer.stop();
  return active;
}

void RepoView::resumeLogTimer(bool suspended) {
  if (suspended)
    mLogTimer.start(2000);
}

bool RepoView::checkForConflicts(LogEntry *parent, const QString &action) {
  DebugRefresh("Has conflicts: " << mRepo.index().hasConflicts());
  // Check for conflicts.
  if (!mRepo.index().hasConflicts())
    return false;

  QString error = tr("There was a merge conflict.");
  LogEntry *entry = parent->addEntry(LogEntry::Error, error);

  QString help = tr("Resolve conflicts, then commit to conclude "
                    "the %1. See <a href='expand'>details</a>.");
  QString conflicts = tr("Resolve conflicts in each conflicted (!) file in "
                         "one of the following ways:");
  QString hint1 = tr("1. Click the 'Ours' or 'Theirs' button to choose the "
                     "correct change. Then click the 'Save' button to apply.");
  QString hint2 = tr("2. Edit the file in the editor to make a different "
                     "change. Remember to remove conflict markers.");
  QString hint3 = tr("3. Use an external merge tool. Right-click on the "
                     "files in the list and choose 'External Merge'.");
  QString mark = tr("After all conflicts in the file are resolved, "
                    "click the check box to mark it as resolved.");
  QString commit = tr("After all conflicted files are staged, "
                      "commit to conclude the %1.");
  LogEntry *details = entry->addEntry(LogEntry::Hint, help.arg(action));
  LogEntry *resolve = details->addEntry(LogEntry::Entry, conflicts);
  resolve->addEntry(LogEntry::Entry, hint1);
  resolve->addEntry(LogEntry::Entry, hint2);
  resolve->addEntry(LogEntry::Entry, hint3);
  details->addEntry(LogEntry::Entry, mark);
  details->addEntry(LogEntry::Entry, commit.arg(action));
  mLogPanel->setEntryExpanded(details, false);

  if (action != tr("squash")) {
    QString abort = tr("You can <a href='action:abort'>abort</a> the %1 "
                       "to return the repository to its previous state.");
    entry->addEntry(LogEntry::Hint, abort.arg(action));
  }

  refresh(false);
  return true;
}

git::Signature RepoView::getSignature(const ContributorInfo &info) {
  if (info.commitDateType != ContributorInfo::SelectedDateTimeType::Current)
    return mRepo.signature(info.name, info.email, info.commitDate);

  return mRepo.signature(info.name, info.email);
}

bool RepoView::match(QObject *search, QObject *parent) {
  QObjectList children = parent->children();
  for (auto child : children) {
    if (child == search)
      return true;

    if (match(search, child))
      return true;
  }
  return false;
}

RepoView::DetailSplitterWidgets
RepoView::detailSplitterMaximize(bool maximized,
                                 DetailSplitterWidgets maximizeWidget) {
  Q_UNUSED(maximizeWidget)

  // Maximizing hides the panels around the graph or the diff.
  if (maximized != mMaximized) {
    mMaximized = maximized;
    emit maximizedChanged();
  }

  return maximized ? DetailSplitterWidgets::SideBar
                   : DetailSplitterWidgets::NotDefined;
}

#include "RepoView.moc"
