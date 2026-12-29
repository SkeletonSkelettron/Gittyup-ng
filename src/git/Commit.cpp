//
//          Copyright (c) 2016, Scientific Toolworks, Inc.
//
// This software is licensed under the MIT License. The LICENSE.md file
// describes the conditions under which this software may be distributed.
//
// Author: Jason Haslam
//

#include "Commit.h"
#include "Signing.h"
#include "Cli.h"
#include "Diff.h"
#include "Patch.h"
#include "Reference.h"
#include "Repository.h"
#include "RevWalk.h"
#include "Signature.h"
#include "TagRef.h"
#include "Tree.h"
#include "git2/annotated_commit.h"
#include "git2/config.h"
#include "git2/diff.h"
#include "git2/refs.h"
#include "git2/commit.h"
#include <QDateTime>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QRegularExpression>
#include <QStringConverter>
#include <QStringDecoder>
#include <QVector>

namespace git {

namespace {

QString sEmojiFile;
QMap<QString, QString> sEmojiCache;

// The commit in which git stash keeps the untracked files. It's the third
// parent of the stash, and has no parents itself.
Commit untrackedFiles(const QList<Commit> &parents) {
  if (parents.size() != 3)
    return Commit();

  Commit commit = parents.last();
  bool untracked = commit.summary().startsWith("untracked files on ") &&
                   commit.parents().isEmpty();
  return untracked ? commit : Commit();
}

} // namespace

Commit::Commit() : Object() {}

Commit::Commit(git_commit *commit)
    : Object(reinterpret_cast<git_object *>(commit)) {}

Commit::operator git_commit *() const {
  return reinterpret_cast<git_commit *>(d.data());
}

bool Commit::isMerge() const { return git_commit_parentcount(*this) > 1; }

QString Commit::summary(MessageOptions options) const {
  QString msg = decodeMessage(git_commit_summary(*this));
  return (options & SubstituteEmoji) ? substituteEmoji(msg) : msg;
}

QString Commit::body(MessageOptions options) const {
  QString msg = decodeMessage(git_commit_body(*this));
  return (options & SubstituteEmoji) ? substituteEmoji(msg) : msg;
}

QString Commit::message(MessageOptions options) const {
  QString msg = decodeMessage(git_commit_message(*this));
  return (options & SubstituteEmoji) ? substituteEmoji(msg) : msg;
}

QString Commit::description() const {
  // Build list of candidates.
  QHash<Id, TagRef> candidates;
  for (const TagRef &tag : repo().tags()) {
    if (Commit commit = tag.target())
      candidates.insert(commit.id(), tag);
  }

  if (candidates.isEmpty())
    return QString();

  // Check for exact match.
  auto it = candidates.constFind(id());
  if (it != candidates.constEnd())
    return it->name();

  // Walk through parent commits to find one of the candiates
  RevWalk walk = walker(GIT_SORT_TOPOLOGICAL);
  if (!walk.isValid())
    return QString();

  Commit commit = walk.next();
  while (commit.isValid()) {
    auto it = candidates.constFind(commit.id());
    if (it != candidates.constEnd())
      return QString("%1 +%2").arg(it->name()).arg(difference(commit));
    else
      commit = walk.next();
  }
  return QString();
}

QString Commit::detachedHeadName() const {
  for (const TagRef &tag : repo().tags()) {
    if (tag.target().id() == id())
      return tag.name();
  }

  return shortId();
}

AnnotatedCommit Commit::annotatedCommit() const {
  git_annotated_commit *commit = nullptr;
  git_repository *repo = git_object_owner(d.data());
  git_annotated_commit_lookup(&commit, repo, git_object_id(d.data()));
  return AnnotatedCommit(commit, repo);
}

Signature Commit::author() const {
  return const_cast<git_signature *>(git_commit_author(*this));
}

Signature Commit::committer() const {
  return const_cast<git_signature *>(git_commit_committer(*this));
}

Diff Commit::diff(const git::Commit &commit, int contextLines,
                  bool ignoreWhitespace) const {
  Tree old;
  Tree untracked;
  if (commit.isValid()) {
    old = commit.tree();
  } else {
    QList<Commit> parents = this->parents();
    if (!parents.isEmpty())
      old = parents.first().tree();
    if (Commit files = untrackedFiles(parents))
      untracked = files.tree();
  }

  git_repository *repo = git_object_owner(d.data());

  git_config *cfg = NULL;
  int32_t context_lines = 3;

  // Fetch the config value if contextLines is invalid
  if (contextLines < 0) {
    if (git_repository_config(&cfg, repo) == 0) {
      git_config_get_int32(&context_lines, cfg, "diff.context");
      git_config_free(cfg);
    }
  } else {
    context_lines = contextLines;
  }

  git_diff_options opts = GIT_DIFF_OPTIONS_INIT;
#ifdef USE_SYSTEM_LIBGIT2
  opts.context_lines = (uint32_t)context_lines;
#else
  opts.context_lines = context_lines;
#endif
  opts.flags |= GIT_DIFF_INCLUDE_TYPECHANGE;
  if (ignoreWhitespace)
    opts.flags |= GIT_DIFF_IGNORE_WHITESPACE;

  git_diff *diff = nullptr;
  git_diff_tree_to_tree(&diff, repo, old, tree(), &opts);

  // The tree of a stash doesn't have the untracked files.
  if (diff && untracked.isValid()) {
    git_diff *files = nullptr;
    if (!git_diff_tree_to_tree(&files, repo, nullptr, untracked, &opts))
      git_diff_merge(diff, files);
    git_diff_free(files);
  }

  return Diff(diff);
}

Tree Commit::tree() const {
  git_tree *tree = nullptr;
  git_commit_tree(&tree, *this);
  return Tree(tree);
}

QList<Commit> Commit::parents() const {
  QList<Commit> list;
  int count = git_commit_parentcount(*this);
  for (int i = 0; i < count; ++i) {
    git_commit *parent = 0;
    if (git_commit_parent(&parent, *this, i))
      continue; // FIXME: Report error?

    list.append(Commit(parent));
  }

  return list;
}

QList<Reference> Commit::refs() const {
  // Add detached HEAD.
  QList<Reference> refs;
  Repository repo = this->repo();
  if (repo.isHeadDetached()) {
    Reference head = repo.head();
    if (head.isValid() && head.target().id() == id())
      refs.append(head);
  }

  // Iterate over references.
  git_reference_iterator *it = nullptr;
  if (git_reference_iterator_new(&it, repo))
    return QList<Reference>();

  git_reference *ref = nullptr;
  const git_oid *id = git_object_id(d.data());
  while (!git_reference_next(&ref, it)) {
    git_object *obj = nullptr;
    if (!git_reference_peel(&obj, ref, GIT_OBJECT_COMMIT) &&
        git_oid_equal(git_object_id(obj), id)) {
      refs.append(Reference(ref));
    } else {
      git_reference_free(ref);
    }

    git_object_free(obj);
  }

  git_reference_iterator_free(it);

  return refs;
}

RevWalk Commit::walker(int sort, bool firstCommitOnly) const {
  git_revwalk *revwalk = nullptr;
  if (git_revwalk_new(&revwalk, git_object_owner(d.data())))
    return RevWalk();

  RevWalk walker(revwalk);
  if (!walker.push(*this))
    return RevWalk();

  if (firstCommitOnly && git_revwalk_simplify_first_parent(revwalk))
    return RevWalk();

  walker.mFirstParent = firstCommitOnly;

  git_revwalk_sorting(revwalk, sort);

  return walker;
}

int Commit::difference(const Commit &commit) const {
  // Check for the same commit.
  if (id() == commit.id())
    return 0;

  RevWalk walk = walker();
  if (!walk.isValid() || !walk.hide(commit))
    return 0;

  int result = 0;
  while (walk.next().isValid())
    ++result;

  return result;
}

bool Commit::revert() const {
  Repository repo = this->repo();
  int state = repo.state();

  QStringList args = {"revert", "--no-commit", id().toString()};
  if (repo.forcesDiff3Conflicts())
    args = QStringList{"-c", "merge.conflictStyle=diff3"} + args;

  // Like cherry-pick, see Repository::cherryPick().
  QString staged = repo.stagedChangesError();
  if (!staged.isEmpty()) {
    emit repo.notifier()->gitCommandFailed(tr("revert commit"), staged);
    return false;
  }

  git::Cli cli(repo.workdir().path());
  RunResult result = cli.run(args);

  if (repo.state() != state)
    emit repo.notifier()->stateChanged();

  // Conflicts are left for the view to report, as with libgit2.
  repo.index().read();
  if (result.exitCode != 0 && !repo.index().hasConflicts()) {
    emit repo.notifier()->gitCommandFailed(tr("revert commit"),
                                           QString::fromUtf8(result.errors));
    return false;
  }

  // Nothing is staged when the branch doesn't have the changes, like when
  // the commit is on another branch or reverted already. git doesn't commit
  // nothing either.
  if (result.exitCode == 0 && repo.stagedChangesError().isEmpty()) {
    repo.cleanupState();
    emit repo.notifier()->gitCommandFailed(
        tr("revert commit"),
        tr("Nothing to revert: the current branch doesn't have the changes of "
           "the commit."));
    return false;
  }

  return true;
}

QString Commit::signatureKind() const {
  return Signing::signatureKind(repo(), git_commit_id(*this));
}

bool Commit::amend(const Signature &author, const Signature &committer,
                   const QString &commitMessage, bool staged) const {
  Repository repo = this->repo();

  // HEAD may have moved on since the amend started, like while the dialog of
  // the amend is open. Its commits stay then.
  if (repo.head().targetId() != id()) {
    Repository::setError(GIT_ERROR_REFERENCE,
                         tr("HEAD moved since the amend started."));
    return false;
  }

  QStringList args = {"commit", "--amend", "--allow-empty",
                      "--cleanup=verbatim", "--no-verify"};

  // --only without paths leaves the index out, and the staged changes stay
  // staged.
  if (!staged)
    args << "--only";

  // Keep what isn't given. git keeps the author, but not the committer.
  if (author.isValid())
    args << QString("--author=%1 <%2>").arg(author.name(), author.email())
         << "--date=" + gitDate(author.date());
  args << "-F"
       << "-";

  Signature sig = committer.isValid() ? committer : this->committer();
  QMap<QString, QString> env = {{"GIT_COMMITTER_NAME", sig.name()},
                                {"GIT_COMMITTER_EMAIL", sig.email()},
                                {"GIT_COMMITTER_DATE", gitDate(sig.date())}};
  Cli cli(repo.workdir().path());
  RunResult result = cli.run(args, commitMessage.toUtf8(), env);

  if (result.exitCode != 0) {
    Repository::setError(GIT_ERROR_OBJECT,
                         QString::fromUtf8(result.errors).trimmed());
    return false;
  }
  emit repo.notifier()->referenceUpdated(repo.head());
  return true;
}

bool Commit::reset(git_reset_t type, bool triggerReferenceUpdated) const {
  QStringList args = {"reset"};
  if (type == GIT_RESET_SOFT) {
    args.append("--soft");
  } else if (type == GIT_RESET_MIXED) {
    args.append("--mixed");
  } else if (type == GIT_RESET_HARD) {
    args.append("--hard");
  }

  return runReset(args, type == GIT_RESET_HARD, triggerReferenceUpdated);
}

bool Commit::resetMerge() const {
  // git restore refuses unmerged files, like the ones deleted on one side.
  return runReset({"reset", "--merge"}, true, true);
}

bool Commit::runReset(QStringList args, bool hard,
                      bool triggerReferenceUpdated) const {
  args.append("-q");
  args.append(id().toString());

  Repository repo = this->repo();
  int state = repo.state();

  RunResult result = git::Cli(repo.workdir().path()).run(args);
  if (result.exitCode != 0) {
    emit repo.notifier()->gitCommandFailed(tr("reset commit"),
                                           QString::fromUtf8(result.errors));
    return false;
  }

  if (triggerReferenceUpdated)
    emit repo.notifier()->referenceUpdated(repo.head(), hard);
  if (repo.state() != state) {
    Patch::clearConflictResolutions(repo);
    emit repo.notifier()->stateChanged();
  }

  return true;
}

bool Commit::isStarred() const { return repo().isCommitStarred(id()); }

void Commit::setStarred(bool starred) {
  repo().setCommitStarred(id(), starred);
}

QString Commit::decodeMessage(const char *msg) const {
  if (const char *encoding = git_commit_message_encoding(*this)) {
    auto conv = QStringConverter::encodingForName(encoding);
    if (conv.has_value())
      return QStringDecoder{conv.value()}.decode(msg);
  }

  return msg;
}

QString Commit::substituteEmoji(const QString &text) const {
  if (sEmojiFile.isEmpty())
    return text;

  // Populate cache.
  if (sEmojiCache.isEmpty()) {
    QFile file(sEmojiFile);
    if (file.open(QFile::ReadOnly)) {
      QJsonDocument doc = QJsonDocument::fromJson(file.readAll());
      for (const QJsonValue &val : doc.array()) {
        QJsonObject obj = val.toObject();
        QString emoji = obj.value("emoji").toString();
        if (!emoji.isEmpty()) {
          for (const QJsonValue &alias : obj.value("aliases").toArray())
            sEmojiCache[alias.toString()] = emoji;
        }
      }
    }
  }

  // Build list of matches.
  QList<QRegularExpressionMatch> matches;
  QRegularExpression re(":((\\w|_)+):");
  QRegularExpressionMatchIterator it = re.globalMatch(text);
  while (it.hasNext())
    matches.prepend(it.next());

  // Substitute in reverse order.
  QString result = text;
  for (const QRegularExpressionMatch &match : matches) {
    auto it = sEmojiCache.constFind(match.captured(1));
    if (it != sEmojiCache.constEnd())
      result.replace(match.capturedStart(), match.capturedLength(), it.value());
  }

  return result;
}

void Commit::setEmojiFile(const QString &file) { sEmojiFile = file; }

Blob Commit::blob(const QString &file) const {
  git::Blob blob;

  if (!isValid())
    return blob;

  // searching for the correct blob
  auto list = file.split("/");
  bool found = false;
  auto t = tree();
  if (!t.isValid())
    return blob;

  for (int path_depth = 0; path_depth < list.count(); path_depth++) {
    auto element = list[path_depth];
    found = false;
    for (int i = 0; i < t.count(); ++i) {
      auto n = t.name(i);
      if (n == element) {
        if (path_depth >= list.count() - 1)
          blob = t.object(i);
        else
          t = t.object(i);
        found = true;
        break;
      }
    }
    if (!found)
      break;
  }
  return blob;
}

} // namespace git
