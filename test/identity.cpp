//
//          Copyright (c) 2026, Gittyup contributors
//
// This software is licensed under the MIT License. The LICENSE.md file
// describes the conditions under which this software may be distributed.
//

#include "Test.h"
#include "git/Commit.h"
#include "git/Config.h"
#include "git/Index.h"
#include "git/Signature.h"
#include "log/LogEntry.h"
#include "ui/DetailView.h"
#include "ui/MainWindow.h"
#include "ui/RepoView.h"
#include "git2/common.h"
#include "git2/config.h"
#include <QFile>

using namespace QTest;

// Without user.name and user.email nothing is committed, and the log says
// where to set them: Gittyup-ng doesn't make up a name and an email.
class TestIdentity : public QObject {
  Q_OBJECT

private slots:
  void initTestCase();
  void commit();
  void cleanupTestCase();

private:
  LogEntry *lastEntry() const;
  static bool contains(LogEntry *entry, const QString &text);

  QTemporaryDir mHome;
  QTemporaryDir mDir;
  git::Repository mRepo;
  MainWindow *mWindow = nullptr;
  RepoView *mView = nullptr;
};

void TestIdentity::initTestCase() {
  // An empty global configuration, for libgit2 and for git.
  QVERIFY(mHome.isValid());
  QByteArray home = mHome.path().toUtf8();
  git_libgit2_opts(GIT_OPT_SET_SEARCH_PATH, GIT_CONFIG_LEVEL_GLOBAL,
                   home.constData());
  git_libgit2_opts(GIT_OPT_SET_SEARCH_PATH, GIT_CONFIG_LEVEL_XDG,
                   home.constData());
  qputenv("GIT_CONFIG_GLOBAL", mHome.filePath("gitconfig").toUtf8());
  for (const char *name :
       {"GIT_AUTHOR_NAME", "GIT_AUTHOR_EMAIL", "GIT_COMMITTER_NAME",
        "GIT_COMMITTER_EMAIL", "EMAIL"})
    qunsetenv(name);

  mRepo = git::Repository::init(mDir.path());
  QVERIFY(mRepo.isValid());
  QVERIFY(!mRepo.defaultSignature().isValid());

  mWindow = new MainWindow(mRepo);
  mWindow->show();
  QVERIFY(qWaitForWindowExposed(mWindow));
  mView = mWindow->currentView();
}

void TestIdentity::commit() {
  QFile file(mRepo.workdir().filePath("a.txt"));
  QVERIFY(file.open(QFile::WriteOnly));
  file.write("a\n");
  file.close();
  mRepo.index().setStaged({"a.txt"}, true);

  DetailView *details = mView->detailView();
  QCOMPARE(details->authorText(), QString("not set"));

  QVERIFY(!mView->commit(QString("Add a.txt")));
  QVERIFY(mRepo.isHeadUnborn());
  LogEntry *entry = lastEntry();
  QVERIFY(contains(entry, "user name and email aren't set"));
  QVERIFY(contains(entry, "action:config?global=true"));

  // Once they're set, the commit records them.
  mRepo.gitConfig().setValue("user.name", QString("Ada Lovelace"));
  mRepo.gitConfig().setValue("user.email", QString("ada@example.test"));
  QCOMPARE(details->authorText(), QString("Ada Lovelace <ada@example.test>"));

  QVERIFY(mView->commit(QString("Add a.txt")));
  git::Commit head = mRepo.head().target();
  QCOMPARE(head.author().name(), QString("Ada Lovelace"));
  QCOMPARE(head.author().email(), QString("ada@example.test"));
  QCOMPARE(head.committer().email(), QString("ada@example.test"));
}

void TestIdentity::cleanupTestCase() {
  delete mWindow;
  mWindow = nullptr;
}

LogEntry *TestIdentity::lastEntry() const {
  // The root of the log is the entry that isn't in another entry.
  for (LogEntry *entry : mView->findChildren<LogEntry *>()) {
    if (!qobject_cast<LogEntry *>(entry->parent()))
      return entry->entries().isEmpty() ? nullptr : entry->entries().last();
  }

  return nullptr;
}

bool TestIdentity::contains(LogEntry *entry, const QString &text) {
  if (!entry)
    return false;

  if (entry->text().contains(text))
    return true;

  for (LogEntry *child : entry->entries()) {
    if (contains(child, text))
      return true;
  }

  return false;
}

TEST_MAIN(TestIdentity)

#include "identity.moc"
