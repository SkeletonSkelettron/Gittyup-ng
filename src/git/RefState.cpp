//
//          Copyright (c) 2026, Gittyup contributors
//
// This software is licensed under the MIT License. The LICENSE.md file
// describes the conditions under which this software may be distributed.
//

#include "RefState.h"
#include "Cli.h"
#include "Config.h"
#include "Reference.h"
#include "Repository.h"
#include "git2/buffer.h"
#include "git2/config.h"
#include "git2/refs.h"
#include "git2/repository.h"
#include <algorithm>

namespace git {

namespace {

const QString kHeads = "refs/heads/";
const QString kTags = "refs/tags/";

QString configString(git_config *config, const QString &key) {
  git_buf buf = GIT_BUF_INIT;
  if (git_config_get_string_buf(&buf, config, key.toUtf8()))
    return QString();

  QString result = QString::fromUtf8(buf.ptr, buf.size);
  git_buf_dispose(&buf);
  return result;
}

QString shortName(const QString &name) {
  if (name.startsWith(kHeads))
    return name.mid(kHeads.length());
  if (name.startsWith(kTags))
    return name.mid(kTags.length());
  return name;
}

} // namespace

RefState::RefState(const Repository &repo) {
  if (!repo.isValid())
    return;

  git_repository *raw = repo;
  mValid = true;

  git_reference *head = nullptr;
  if (!git_reference_lookup(&head, raw, "HEAD")) {
    if (git_reference_type(head) == GIT_REFERENCE_SYMBOLIC)
      mHead = git_reference_symbolic_target(head);
    git_reference_free(head);
  }

  git_oid id;
  if (!git_reference_name_to_id(&id, raw, "HEAD"))
    mHeadId = Id(id);

  git_reference_iterator *it = nullptr;
  if (!git_reference_iterator_new(&it, raw)) {
    git_reference *ref = nullptr;
    while (!git_reference_next(&ref, it)) {
      QString name = git_reference_name(ref);
      if (git_reference_type(ref) == GIT_REFERENCE_DIRECT &&
          (isBranch(name) || isTag(name)))
        mRefs.insert(name, Id(git_reference_target(ref)));
      git_reference_free(ref);
    }
    git_reference_iterator_free(it);
  }

  git_config *config = nullptr;
  if (!git_repository_config_snapshot(&config, raw)) {
    for (auto it = mRefs.cbegin(); it != mRefs.cend(); ++it) {
      if (!isBranch(it.key()))
        continue;

      QString name = shortName(it.key());
      QString key = QString("branch.%1.").arg(name);
      QString remote = configString(config, key + "remote");
      QString merge = configString(config, key + "merge");
      if (!remote.isEmpty() || !merge.isEmpty())
        mUpstreams.insert(name, {remote, merge});
    }
    git_config_free(config);
  }
}

void RefState::addTags(const RefState &state) {
  for (auto it = state.mRefs.cbegin(); it != state.mRefs.cend(); ++it) {
    if (isTag(it.key()) && !mRefs.contains(it.key()))
      mRefs.insert(it.key(), it.value());
  }
}

QStringList RefState::changes(const RefState &state) const {
  QStringList names;
  if (mHead != state.mHead || mHeadId != state.mHeadId)
    names.append("HEAD");

  for (auto it = mRefs.cbegin(); it != mRefs.cend(); ++it) {
    auto other = state.mRefs.constFind(it.key());
    if (other == state.mRefs.cend() || other.value() != it.value())
      names.append(it.key());
  }

  for (auto it = state.mRefs.cbegin(); it != state.mRefs.cend(); ++it) {
    if (!mRefs.contains(it.key()))
      names.append(it.key());
  }

  return names;
}

bool RefState::matches(const RefState &state, const QStringList &names) const {
  for (const QString &name : names) {
    if (name == "HEAD") {
      if (mHead != state.mHead || mHeadId != state.mHeadId)
        return false;
    } else if (mRefs.contains(name) != state.mRefs.contains(name) ||
               mRefs.value(name) != state.mRefs.value(name)) {
      return false;
    }
  }

  return true;
}

bool RefState::operator==(const RefState &rhs) const {
  return mHead == rhs.mHead && mHeadId == rhs.mHeadId && mRefs == rhs.mRefs &&
         mUpstreams == rhs.mUpstreams;
}

bool RefState::canRestore(const Repository &repo, const RefState &current,
                          const QStringList &names, QString *error) const {
  // HEAD can't point to a branch that another worktree checked out, and that
  // branch can't move: its index and its files would stay behind.
  QStringList branches;
  if (names.contains("HEAD") && !mHead.isEmpty() && mHead != current.mHead)
    branches.append(mHead);

  for (const QString &name : names) {
    auto it = mRefs.constFind(name);
    auto old = current.mRefs.constFind(name);
    if (isBranch(name) && it != mRefs.cend() && old != current.mRefs.cend() &&
        it.value() != old.value())
      branches.append(name);
  }

  for (const QString &name : branches) {
    Reference ref = repo.lookupRef(name);
    if (ref.isValid() && ref.isCheckedOutElsewhere()) {
      if (error)
        *error =
            tr("'%1' is checked out in another worktree.").arg(shortName(name));
      return false;
    }
  }

  return true;
}

bool RefState::restore(const Repository &repo, const RefState &current,
                       const QStringList &names, const QString &message,
                       QString *error) const {
  QString text;
  if (change(repo, current, names, message, text))
    return true;

  // Change back what was changed already, so that it can be tried again.
  QString ignored;
  current.change(repo, RefState(repo), names, message, ignored);

  if (error)
    *error = text;
  return false;
}

bool RefState::change(const Repository &repo, const RefState &current,
                      const QStringList &names, const QString &message,
                      QString &error) const {
  if (!canRestore(repo, current, names, &error))
    return false;

  RepositoryNotifier *notifier = repo.notifier();

  auto fail = [&error](const QString &text) {
    error = text;
    return false;
  };

  QStringList created;
  QStringList moved;
  QStringList removed;
  for (const QString &name : names) {
    auto it = mRefs.constFind(name);
    auto old = current.mRefs.constFind(name);
    bool has = (it != mRefs.cend());
    bool had = (old != current.mRefs.cend());
    if (has && !had) {
      created.append(name);
    } else if (has && old.value() != it.value()) {
      moved.append(name);
    } else if (had && !has) {
      removed.append(name);
    }
  }

  Cli cli(repo.workdir().path());
  auto updateRefs = [&](const QStringList &lines) {
    QStringList args = {"update-ref", "--no-deref", "--stdin"};
    if (!message.isEmpty())
      args.append({"-m", message});
    return cli.run(args, (lines.join('\n') + '\n').toUtf8());
  };

  auto detachHead = [&](const Id &id, const Id &oldId) {
    // A null new id would delete HEAD.
    if (!id.isValid())
      return fail(tr("Unable to detach HEAD without a commit."));

    QString command = QString("update HEAD %1").arg(id.toString());
    if (oldId.isValid())
      command += ' ' + oldId.toString();

    RunResult result = updateRefs({command});
    if (result.exitCode != 0) {
      return fail(tr("Unable to restore HEAD - %1")
                      .arg(QString::fromUtf8(result.errors).trimmed()));
    }
    return true;
  };

  auto remove = [&](const QString &name) {
    Reference ref = repo.lookupRef(name);
    if (!ref.isValid())
      return true;

    emit notifier->referenceAboutToBeRemoved(ref);

    RunResult result;
    bool unborn = (name == current.mHead && name == mHead);
    if (isBranch(name) && !unborn) {
      // git branch protects checked-out branches and removes their config.
      result = cli.run({"branch", "-D", "--", shortName(name)});
    } else {
      // Undoing the first commit leaves HEAD pointing to an unborn branch.
      QString oldId = current.mRefs.value(name).toString();
      result = updateRefs({QString("delete %1 %2").arg(name, oldId)});
    }

    if (result.exitCode != 0) {
      return fail(tr("Unable to remove '%1' - %2")
                      .arg(shortName(name),
                           QString::fromUtf8(result.errors).trimmed()));
    }

    emit notifier->referenceRemoved(shortName(name));
    return true;
  };

  // A reference can't be created while another one has its name as a
  // directory, or the name of one of its directories, like 'a' and 'a/b'
  // after a rename. Remove those first. HEAD points to its branch below.
  bool restoresHead = names.contains("HEAD");
  QStringList blocking;
  for (const QString &name : removed) {
    bool blocks = std::any_of(
        created.cbegin(), created.cend(), [&name](const QString &other) {
          return other.startsWith(name + '/') || name.startsWith(other + '/');
        });
    if (!blocks)
      continue;

    // Detach at the same commit before deleting the checked-out branch.
    if (restoresHead && name == current.mHead &&
        !detachHead(current.mHeadId, current.mHeadId))
      return false;

    if (!remove(name))
      return false;

    blocking.append(name);
  }

  // Create and move references together so that HEAD can point to them.
  if (!created.isEmpty() || !moved.isEmpty()) {
    QStringList commands;
    for (const QString &name : created) {
      emit notifier->referenceAboutToBeAdded(shortName(name));
      QString id = mRefs.value(name).toString();
      commands.append(QString("create %1 %2").arg(name, id));
    }

    for (const QString &name : moved) {
      QString id = mRefs.value(name).toString();
      QString oldId = current.mRefs.value(name).toString();
      commands.append(QString("update %1 %2 %3").arg(name, id, oldId));
    }

    RunResult result = updateRefs(commands);
    if (result.exitCode != 0) {
      return fail(tr("Unable to restore references - %1")
                      .arg(QString::fromUtf8(result.errors).trimmed()));
    }

    for (const QString &name : created)
      emit notifier->referenceAdded(repo.lookupRef(name));
    for (const QString &name : moved)
      emit notifier->referenceUpdated(repo.lookupRef(name));
  }

  // A symbolic HEAD only needs updating when the branch changes.
  if (restoresHead && !mHead.isEmpty() && mHead != current.mHead) {
    QStringList args = {"symbolic-ref"};
    if (!message.isEmpty())
      args.append({"-m", message});
    args.append({"HEAD", mHead});

    RunResult result = cli.run(args);
    if (result.exitCode != 0) {
      return fail(tr("Unable to restore HEAD - %1")
                      .arg(QString::fromUtf8(result.errors).trimmed()));
    }
  } else if (restoresHead && mHead.isEmpty() && mHeadId.isValid() &&
             (!current.mHead.isEmpty() || mHeadId != current.mHeadId)) {
    // HEAD follows any changes we just made to its branch.
    Id oldId = current.mHeadId;
    if (created.contains(current.mHead) || moved.contains(current.mHead))
      oldId = mRefs.value(current.mHead);
    if (!detachHead(mHeadId, oldId))
      return false;
  }

  // Remove the references that didn't exist.
  for (const QString &name : removed) {
    if (!blocking.contains(name) && !remove(name))
      return false;
  }

  // Restore the saved values even if the upstream hasn't been fetched.
  auto restoreSetting = [&](const QString &key, const QString &value) {
    if (repo.gitConfig().value<QString>(key) == value)
      return true;

    QStringList args = {"config", "--local"};
    if (value.isEmpty())
      args.append({"--unset-all", "--", key});
    else
      args.append({"--replace-all", "--", key, value});

    RunResult result = cli.run(args);
    // --unset-all returns 5 if the key is already absent locally.
    if (result.exitCode == 0 || (value.isEmpty() && result.exitCode == 5))
      return true;

    return fail(tr("Unable to restore '%1' - %2")
                    .arg(key, QString::fromUtf8(result.errors).trimmed()));
  };

  for (const QString &name : created) {
    if (!isBranch(name))
      continue;

    QString branch = shortName(name);
    QString key = QString("branch.%1.").arg(branch);
    const auto upstream = mUpstreams.value(branch);
    if (!restoreSetting(key + "remote", upstream.first) ||
        !restoreSetting(key + "merge", upstream.second))
      return false;
  }

  emit notifier->referenceUpdated(repo.head());
  return true;
}

bool RefState::isBranch(const QString &name) { return name.startsWith(kHeads); }

bool RefState::isTag(const QString &name) { return name.startsWith(kTags); }

} // namespace git
