//
//          Copyright (c) 2026, Gittyup contributors
//
// This software is licensed under the MIT License. The LICENSE.md file
// describes the conditions under which this software may be distributed.
//

#include "Test.h"
#include "git/Branch.h"
#include "git/Cli.h"
#include "git/Commit.h"
#include "git/Index.h"
#include "git/Signature.h"
#include "git/Tree.h"
#include "ui/DetailView.h"
#include "ui/MainWindow.h"
#include "ui/RepoView.h"
#include "ui/UndoHistory.h"
#include <QFile>

using namespace Test;
using namespace QTest;

// Changes the message of a commit of the checked-out branch from the
// details panel: the commit is replaced, and the commits after it too.
class TestReword : public QObject {
  Q_OBJECT

private slots:
  void initTestCase();
  void tip();
  void older();
  void notRewordable();
  void cleanupTestCase();

private:
  git::Commit commit(const QString &name);
  bool write(const QString &name);
  git::Commit head() { return mRepo->head().target(); }
  QString staged();
  // Select 'commit' once the graph has it.
  bool select(const git::Commit &commit);
  static git::Id treeId(const git::Commit &commit) {
    return git::Object(commit.tree()).id();
  }

  ScratchRepository mRepo;
  MainWindow *mWindow = nullptr;
  RepoView *mView = nullptr;
  git::Commit mBase;
};

void TestReword::initTestCase() {
  mBase = commit("file.txt");

  mWindow = new MainWindow(mRepo);
  mWindow->show();
  QVERIFY(qWaitForWindowExposed(mWindow));
  mView = mWindow->currentView();

  // The initial commit is amended while it's the tip.
  QVERIFY(mView->canReword(mBase));
}

// The tip is amended without the staged changes.
void TestReword::tip() {
  git::Commit a = commit("a.txt");
  QVERIFY(write("staged.txt"));
  mRepo->index().setStaged({"staged.txt"}, true);
  QCOMPARE(staged(), QString("staged.txt"));

  QVERIFY(select(a));
  DetailView *details = mView->detailView();
  QTRY_VERIFY(details->canReword());
  QCOMPARE(details->rawMessage(), a.message());
  QVERIFY(details->reword("  Reworded a\n\nWith a body  "));

  git::Commit reworded = head();
  QVERIFY(reworded.id() != a.id());
  QCOMPARE(reworded.message(), QString("Reworded a\n\nWith a body\n"));
  QCOMPARE(treeId(reworded), treeId(a));
  QCOMPARE(reworded.parents().first().id(), mBase.id());
  QCOMPARE(reworded.author().name(), a.author().name());
  QCOMPARE(reworded.author().email(), a.author().email());
  QCOMPARE(reworded.author().date(), a.author().date());
  QCOMPARE(staged(), QString("staged.txt"));

  // The new commit is selected.
  QTRY_COMPARE(mView->commits().value(0).id(), reworded.id());

  // It's undone like other actions, and the staged changes stay staged.
  UndoHistory *history = mView->undoHistory();
  history->check();
  QVERIFY(history->undoText().startsWith("Reword"));
  QVERIFY(history->undo());
  QCOMPARE(head().id(), a.id());
  QCOMPARE(staged(), QString("staged.txt"));
  QVERIFY(history->redo());
  QCOMPARE(head().id(), reworded.id());

  QVERIFY(Test::commit(mRepo, "Add staged.txt").isValid());
}

// An older commit is replaced, and the commits after it are picked onto it.
void TestReword::older() {
  git::Commit base = head();
  git::Commit a = commit("o1.txt");
  git::Commit b = commit("o2.txt");
  git::Commit c = commit("o3.txt");
  QString branch = mRepo->head().qualifiedName();

  QVERIFY(write("staged2.txt"));
  mRepo->index().setStaged({"staged2.txt"}, true);

  QVERIFY(select(a));
  DetailView *details = mView->detailView();
  QTRY_VERIFY(details->canReword());
  QVERIFY(details->reword("Reworded o1"));

  git::Commit newC = head();
  git::Commit newB = newC.parents().first();
  git::Commit newA = newB.parents().first();
  QCOMPARE(newA.parents().first().id(), base.id());
  QCOMPARE(newA.message(), QString("Reworded o1\n"));
  QCOMPARE(newB.message(), b.message());
  QCOMPARE(newC.message(), c.message());
  QVERIFY(newC.id() != c.id());

  // The files and the authors stay the same.
  QCOMPARE(treeId(newA), treeId(a));
  QCOMPARE(treeId(newB), treeId(b));
  QCOMPARE(treeId(newC), treeId(c));
  QCOMPARE(newB.author().date(), b.author().date());

  // The branch moves, and it stays checked out with the staged changes.
  QCOMPARE(mRepo->head().qualifiedName(), branch);
  QVERIFY(!mRepo->isHeadDetached());
  QCOMPARE(staged(), QString("staged2.txt"));

  QTRY_COMPARE(mView->commits().value(0).id(), newA.id());

  UndoHistory *history = mView->undoHistory();
  history->check();
  QVERIFY(history->undoText().startsWith("Reword"));
  QVERIFY(history->undo());
  QCOMPARE(head().id(), c.id());
  QVERIFY(history->redo());
  QCOMPARE(head().id(), newC.id());

  QVERIFY(Test::commit(mRepo, "Add staged2.txt").isValid());
}

void TestReword::notRewordable() {
  git::Commit tip = head();
  QString main = mRepo->head().name();

  // The initial commit can't be cherry-picked once it's below the tip.
  QVERIFY(!mView->canReword(mBase));

  // A commit of another branch.
  mView->createBranch("side", tip.parents().first(), git::Branch(), true);
  git::Commit side = commit("side.txt");
  mView->checkout(mRepo->lookupBranch(main));
  QCOMPARE(mRepo->head().name(), main);
  QVERIFY(!mView->canReword(side));

  // A merge is amended while it's the tip, but the commits before it can't
  // be reworded without making the history linear.
  git::Cli cli(mRepo->workdir().path());
  git::RunResult result =
      cli.run({"merge", "--no-ff", "--no-edit", "-m", "Merge side", "side"});
  QCOMPARE(result.exitCode, 0);
  git::Commit merge = head();
  QCOMPARE(merge.parents().size(), 2);
  QVERIFY(mView->canReword(merge));
  QVERIFY(!mView->canReword(tip));
  QVERIFY(!mView->canReword(side));

  git::Commit after = commit("after.txt");
  QVERIFY(mView->canReword(after));
  QVERIFY(!mView->canReword(merge));

  // It fails rather than flattening the history.
  QVERIFY(!mView->reword(tip, "Flattened"));
  QCOMPARE(head().id(), after.id());

  // A detached HEAD has no branch to move.
  mView->checkout(after, git::Reference(), true);
  QVERIFY(mRepo->isHeadDetached());
  QVERIFY(!mView->canReword(after));
}

void TestReword::cleanupTestCase() {
  delete mWindow;
  mWindow = nullptr;
}

bool TestReword::write(const QString &name) {
  QFile file(mRepo->workdir().filePath(name));
  if (!file.open(QFile::WriteOnly | QFile::Truncate))
    return false;
  file.write(name.toUtf8() + "\n");
  return true;
}

git::Commit TestReword::commit(const QString &name) {
  if (!write(name))
    return git::Commit();

  mRepo->index().setStaged({name}, true);
  return Test::commit(mRepo, QString("Add %1").arg(name));
}

QString TestReword::staged() {
  git::Cli cli(mRepo->workdir().path());
  return QString::fromUtf8(cli.run({"diff", "--cached", "--name-only"}).output)
      .trimmed();
}

bool TestReword::select(const git::Commit &commit) {
  for (int i = 0; i < 100; ++i) {
    mView->selectCommit(commit, QString());
    if (mView->commits().value(0).id() == commit.id())
      return true;
    qWait(50);
  }
  return false;
}

TEST_MAIN(TestReword)

#include "reword.moc"
