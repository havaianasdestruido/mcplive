/*
    SPDX-FileCopyrightText: 2017 Nicolas Carion
    SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/

#pragma once

#include "undohelper.hpp"
#include <QReadWriteLock>

/** This file contains a collection of macros that can be used in model related classes.
    The class only needs to have the following members:
    - For Push_undo : std::weak_ptr<DocUndoStack> m_undoStack;  this is a pointer to the undoStack
    - For Update_undo_redo: mutable QReadWriteLock m_lock; This is a lock that ensures safety in case of concurrent access. Note that the mutex must be
   recursive.

    See for example TimelineModel.

    Note that there also exists a version of update_undo_redo without the need for a lock (but prefer the mutex version where applicable)
*/

/** This convenience macro adds lock/unlock ability to a given lambda function
   Note that it is automatically called when you push the lambda so you shouldn't have
   to call it directly yourself
*/
#define LOCK_IN_LAMBDA(lambda)                                                                                                                                 \
    lambda = [this, lambda = std::move(lambda)]() {                                                                                                            \
        /* RAII: manual lock/unlock left m_lock locked forever (deadlock on   */                                                                             \
        /* every later model access) if the lambda threw (bad_alloc,        */                                                                             \
        /* std::out_of_range from .at() in undo/redo operations).           */                                                                             \
        QWriteLocker locker(&m_lock);                                                                                                                          \
        return lambda();                                                                                                                                       \
    };

/** This convenience macro locks the mutex for reading.
Note that it might happen that a thread is executing a write operation that requires
reading a Read-protected property. In that case, we try to write lock it first (this will be granted since the lock is recursive)

mcplive perf: the previous implementation heap-allocated two locker objects
(2x new + 2x delete, plus a redundant unlock/relock) on every READ_LOCK(),
and READ_LOCK() sits in the hottest model paths (TimelineItemModel::data()
per role per delegate, index()/parent()/rowCount(), every clip/track/group
getter, often nested several deep). This stack RAII guard preserves the exact
locking semantics -- write lock if tryLockForWrite() succeeds (free lock or
recursive write already held by this thread), otherwise a (recursive) read
lock -- with zero allocation. The guard name is counter-unique so two READ_LOCK()
in one scope no longer collide either.
*/
class ReadLockGuard
{
public:
    explicit ReadLockGuard(QReadWriteLock *lock)
        : m_lock(lock)
    {
        if (!m_lock->tryLockForWrite()) {
            m_lock->lockForRead();
        }
    }
    ~ReadLockGuard() { m_lock->unlock(); }
    ReadLockGuard(const ReadLockGuard &) = delete;
    ReadLockGuard &operator=(const ReadLockGuard &) = delete;

private:
    QReadWriteLock *m_lock;
};
#define READ_LOCK_CONCAT_(a, b) a##b
#define READ_LOCK_CONCAT(a, b) READ_LOCK_CONCAT_(a, b)
#define READ_LOCK() ReadLockGuard READ_LOCK_CONCAT(readLockGuard_, __COUNTER__)(&m_lock)

/** @brief This macro takes some lambdas that represent undo/redo for an operation and the text (name) associated with this operation
 * The lambdas are transformed to make sure they lock access to the class they operate on.
 * Then they are added on the undoStack
 */
#define PUSH_UNDO(undo, redo, text)                                                                                                                            \
    if (auto ptr = m_undoStack.lock()) {                                                                                                                       \
        ptr->push(new FunctionalUndoCommand(undo, redo, text));                                                                                                \
    } else {                                                                                                                                                   \
        qDebug() << "ERROR : unable to access undo stack";                                                                                                     \
        Q_ASSERT(false);                                                                                                                                       \
    }

/** @brief This macro takes as parameter one atomic operation and its reverse, and update
 * the undo and redo functional stacks/queue accordingly
 * This should be used in the rare case where we don't need a lock mutex. In general, prefer the other version
 * mcplive perf: undo/redo are flat chains (see undohelper.hpp), not nested
 * lambdas. Order and short-circuiting are unchanged: undo runs reverse
 * first, then the previous undo steps, both regardless of each other's
 * result; redo runs the previous redo steps first, then operation,
 * likewise. Copying the finished chain into the undo command is O(1)
 * instead of a recursive copy of every nested std::function, and
 * executing/destroying a large composite no longer recurses per step.
 */
#define UPDATE_UNDO_REDO_NOLOCK(operation, reverse, undo, redo)                                                                                                \
    undoChainPrependAlways(undo, reverse);                                                                                                                     \
    undoChainAppendAlways(redo, operation);
/** @brief This macro takes as parameter one atomic operation and its reverse, and update
 *  the undo and redo functional stacks/queue accordingly
 *  It will also ensure that operation and reverse are dealing with mutexes
 */
#define UPDATE_UNDO_REDO(operation, reverse, undo, redo)                                                                                                       \
    LOCK_IN_LAMBDA(operation)                                                                                                                                  \
    LOCK_IN_LAMBDA(reverse)                                                                                                                                    \
    UPDATE_UNDO_REDO_NOLOCK(operation, reverse, undo, redo)
