/*
    SPDX-FileCopyrightText: 2017 Nicolas Carion
    SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/

#include "undohelper.hpp"
#ifdef CRASH_AUTO_TEST
#include "logger.hpp"
#endif
#include <QDebug>
#include <QTime>
#include <algorithm>
#include <array>
#include <chrono>
#include <deque>
#include <memory>
#include <utility>

namespace {
// One instruction in a flat undo/redo chain. See undohelper.hpp for the
// semantics each flavour must preserve when flavours are mixed.
//
// - Always: runs unconditionally.
// - Gated: runs only if the gateCount instructions immediately before it
//   all succeeded (a skipped instruction counts as failed). gateCount is
//   the chain length when the step was appended, so it names exactly the
//   steps the old nested lambda would have AND-ed together; later
//   prepends insert before those steps, never between them, so the
//   "immediately before" window keeps naming the same steps.
// - Marker: written right after a PrependGated operation; if that
//   operation (the instruction immediately before the marker) failed,
//   the next span instructions -- the chain as it was at prepend time --
//   are skipped. Later appends land beyond span and are not skipped by
//   this marker, matching the old lambda nesting.
struct ChainStep {
    Fun fn;
    std::size_t gateCount = 0;
    std::size_t span = 0;
    enum class Kind { Always, Gated, Marker } kind = Kind::Always;
};

struct UndoChain {
    std::shared_ptr<std::deque<ChainStep>> steps;
    std::size_t count = 0;

    bool operator()() const
    {
        // Hold the deque alive and snapshot the length: a step that
        // somehow extends this same chain must not change what this
        // execution runs (the old nested lambda was immutable once built).
        const auto held = steps;
        const std::size_t n = count;
        const std::deque<ChainStep> &deque = *held;
        // falsePrefix[i] = number of failed/skipped instructions among
        // the first i, so a Gated step checks its window in O(1).
        // Small chains (the common undo) use a stack buffer.
        std::array<int, 65> stackPrefix{};
        std::unique_ptr<int[]> heapPrefix;
        int *falsePrefix = stackPrefix.data();
        if (n >= stackPrefix.size()) {
            heapPrefix = std::make_unique<int[]>(n + 1);
            falsePrefix = heapPrefix.get();
        }
        falsePrefix[0] = 0;
        bool result = true;
        bool lastResult = true;
        std::size_t i = 0;
        while (i < n) {
            const ChainStep &step = deque[i];
            if (step.kind == ChainStep::Kind::Marker) {
                // The marker gates on its own operation only (the
                // instruction immediately before it, whose result is in
                // lastResult), not on the cumulative result: an Always
                // step prepended before the pair may have failed without
                // stopping the gated chain (UPDATE_UNDO_REDO after
                // PUSH_FRONT_LAMBDA).
                const bool operationSucceeded = lastResult;
                falsePrefix[i + 1] = falsePrefix[i];
                lastResult = true;
                ++i;
                if (!operationSucceeded) {
                    const std::size_t skip = std::min(step.span, n - i);
                    for (std::size_t j = 0; j < skip; ++j) {
                        falsePrefix[i + j + 1] = falsePrefix[i + j] + 1;
                    }
                    result = false;
                    lastResult = false;
                    i += skip;
                }
                continue;
            }
            bool stepResult = false;
            if (step.kind == ChainStep::Kind::Always || falsePrefix[i] == falsePrefix[i - std::min(step.gateCount, i)]) {
                stepResult = step.fn();
            }
            falsePrefix[i + 1] = falsePrefix[i] + (stepResult ? 0 : 1);
            result = stepResult && result;
            lastResult = stepResult;
            ++i;
        }
        return result;
    }
};

// Return the chain stored in `chain`, wrapping a plain (or empty) Fun as
// the first Always step. Copy-on-write: if another Fun copy shares the
// deque, detach before mutating so the copy keeps its snapshot.
UndoChain &ensureChain(Fun &chain)
{
    if (auto *existing = chain.target<UndoChain>()) {
        if (existing->steps.use_count() > 1) {
            existing->steps = std::make_shared<std::deque<ChainStep>>(*existing->steps);
        }
        return *existing;
    }
    auto steps = std::make_shared<std::deque<ChainStep>>();
    if (chain) {
        steps->push_back(ChainStep{chain, 0, 0, ChainStep::Kind::Always});
    }
    chain = UndoChain{steps, steps->size()};
    return *chain.target<UndoChain>();
}
} // namespace

void undoChainAppendGated(Fun &chain, const Fun &operation)
{
    UndoChain &flat = ensureChain(chain);
    flat.steps->push_back(ChainStep{operation, flat.count, 0, ChainStep::Kind::Gated});
    ++flat.count;
}

void undoChainPrependGated(Fun &chain, const Fun &operation)
{
    UndoChain &flat = ensureChain(chain);
    flat.steps->push_front(ChainStep{Fun(), 0, flat.count, ChainStep::Kind::Marker});
    flat.steps->push_front(ChainStep{operation, 0, 0, ChainStep::Kind::Always});
    flat.count += 2;
}

void undoChainAppendAlways(Fun &chain, const Fun &operation)
{
    UndoChain &flat = ensureChain(chain);
    flat.steps->push_back(ChainStep{operation, 0, 0, ChainStep::Kind::Always});
    ++flat.count;
}

void undoChainPrependAlways(Fun &chain, const Fun &operation)
{
    UndoChain &flat = ensureChain(chain);
    flat.steps->push_front(ChainStep{operation, 0, 0, ChainStep::Kind::Always});
    ++flat.count;
}

QString undoCommandText(const QString &text)
{
    thread_local QString prefix;
    thread_local int cachedMinute = -1;
    const QTime now = QTime::currentTime();
    const int minute = now.hour() * 60 + now.minute();
    if (minute != cachedMinute) {
        cachedMinute = minute;
        prefix = QStringLiteral("%1:%2 ").arg(now.hour(), 2, 10, QLatin1Char('0')).arg(now.minute(), 2, 10, QLatin1Char('0'));
    }
    QString result;
    result.reserve(prefix.size() + text.size());
    result += prefix;
    result += text;
    return result;
}

qint64 undoNowMs()
{
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

FunctionalUndoCommand::FunctionalUndoCommand(Fun undo, Fun redo, const QString &text, QUndoCommand *parent)
    : QUndoCommand(parent)
    , m_undo(std::move(undo))
    , m_redo(std::move(redo))
    , m_undone(false)
{
    setText(undoCommandText(text));
}

void FunctionalUndoCommand::undo()
{
#ifdef CRASH_AUTO_TEST
    Logger::log_undo(true);
#endif
    // Guard against an empty Fun: calling it would throw std::bad_function_call
    // out of QUndoStack::undo() and leave the stack index inconsistent.
    // Only mark undone on success: a failed undo must not arm redo() to
    // re-execute an operation that was never reverted.
    const bool res = m_undo ? m_undo() : false;
    m_undone = res;
    Q_ASSERT(res);
    QUndoCommand::undo();
}

void FunctionalUndoCommand::redo()
{
    if (m_undone) {
#ifdef CRASH_AUTO_TEST
        Logger::log_undo(false);
#endif
        const bool res = m_redo ? m_redo() : false;
        Q_ASSERT(res);
        // Reset so a redo that is not preceded by an undo (macro children,
        // direct redo() calls) does not re-execute the operation. Keep it
        // armed on failure so a later redo can retry instead of the stack
        // believing the operation was applied.
        m_undone = !res;
    }
    QUndoCommand::redo();
}
