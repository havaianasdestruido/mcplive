/*
    SPDX-FileCopyrightText: 2017 Nicolas Carion
    SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/

#pragma once

#include <functional>
#include <utility>

using Fun = std::function<bool(void)>;

/** @brief Flat undo/redo chains (mcplive perf).
    Composite operations used to build undo/redo as nested lambdas, each
    capturing the previous Fun by move. Building was linear, but everything
    after that was not: copying the finished chain (Core::pushUndo() takes
    const Fun& and FunctionalUndoCommand stores it by value) recursively
    copied every nested std::function -- one heap allocation per step for
    captures over the small-object buffer -- executing it recursed one stack
    frame per step (a 5 000-clip delete/paste/ripple undoes 5 000 frames
    deep), and destroying it recursed the same way. The helpers below keep
    the chain as a flat deque of steps behind a shared_ptr, so building is
    amortized O(1) per step, copying a chain is O(1), and execution and
    destruction are iterative. A copy made before further pushes keeps
    seeing the chain as it was (copy-on-write when a shared chain is
    extended). The operation is copied since callers may reuse it, exactly
    as the old macros did.

    The four flavours preserve the exact execution order and short-circuit
    behaviour of the macros they replace, including when flavours are mixed
    on the same chain:
    - AppendGated (PUSH_LAMBDA): operation runs after the chain, only if
      every step already in the chain succeeded.
    - PrependGated (PUSH_FRONT_LAMBDA): operation runs first; the existing
      chain runs only if it succeeded.
    - AppendAlways (redo side of UPDATE_UNDO_REDO): operation runs after
      the chain regardless of its result.
    - PrependAlways (undo side of UPDATE_UNDO_REDO): operation runs before
      the chain regardless of either result.
    An empty chain is treated as a no-op success instead of throwing
    std::bad_function_call when executed.
*/
void undoChainAppendGated(Fun &chain, const Fun &operation);
void undoChainPrependGated(Fun &chain, const Fun &operation);
void undoChainAppendAlways(Fun &chain, const Fun &operation);
void undoChainPrependAlways(Fun &chain, const Fun &operation);

/** @brief this macro executes an operation after a given lambda, only if
    the lambda succeeded. See undoChainAppendGated. */
#define PUSH_LAMBDA(operation, lambda) undoChainAppendGated(lambda, operation)

/** @brief this macro executes an operation before a given lambda; the
    lambda runs only if the operation succeeded. See undoChainPrependGated. */
#define PUSH_FRONT_LAMBDA(operation, lambda) undoChainPrependGated(lambda, operation)

#include <QUndoCommand>

/** @brief "hh:mm <text>" label for an undo command, as shown in the undo history.
    mcplive perf: every command constructor used to build this with
    QStringLiteral("%1 %2").arg(QTime::currentTime().toString("hh:mm"), text):
    a format-string parse, two temporary QStrings and two arg() passes (each
    reallocating) per push -- and pushes happen per slider/keyframe-drag tick,
    most of which are merged away and deleted immediately. The "hh:mm " prefix
    only changes once a minute, so it is cached (thread_local: command creation
    is not guaranteed to stay on one thread) and the result is built in a
    single reserved allocation.
*/
QString undoCommandText(const QString &text);

/** @brief Monotonic milliseconds for merge-window stamps in undo commands.
    Replaces QTime::currentTime() stamps: no local-time conversion per command,
    and the merge window no longer wraps (msecsTo() goes negative) at midnight.
*/
qint64 undoNowMs();

/** @brief this is a generic class that takes fonctors as undo and redo actions. It just executes them when required by Qt
  Note that QUndoStack actually executes redo() when we push the undoCommand to the stack
  This is bad for us because we execute the command as we construct the undo Function. So to prevent it to be executed twice, there is a small hack in this
  command that prevent redoing if it has not been undone before.
 */
class FunctionalUndoCommand : public QUndoCommand
{
public:
    FunctionalUndoCommand(Fun undo, Fun redo, const QString &text, QUndoCommand *parent = nullptr);
    void undo() override;
    void redo() override;

private:
    Fun m_undo, m_redo;
    bool m_undone;
};
