#pragma once

#include <QString>

#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>

namespace ct {

// Base command interface for per-document Undo/Redo (isolated per ImageDocument).
class IImageUndoCommand {
public:
    virtual ~IImageUndoCommand() = default;
    virtual QString label() const = 0;
    virtual void undo() = 0;
    virtual void redo() = 0;
    virtual bool modifiesPixels() const noexcept { return false; }
    // Optional visitor for deduplicated pixel buffer memory accounting (id, bytes)
    virtual void visitBufferFootprints(
        const std::function<void(std::uint64_t bufferId, std::size_t bytes)> &visitor) const {
        (void)visitor;
    }
};

class ImageHistoryStack final {
public:
    explicit ImageHistoryStack(std::size_t maxDepth = 25)
        : maxDepth_(maxDepth < 1 ? 1 : maxDepth) {}

    // Push a command and immediately execute redo().
    void pushAndExecute(std::unique_ptr<IImageUndoCommand> cmd) {
        if (!cmd) return;
        cmd->redo();
        pushAlreadyExecuted(std::move(cmd));
    }

    // Push a command whose forward effect has already been applied (e.g. async filter).
    void pushAlreadyExecuted(std::unique_ptr<IImageUndoCommand> cmd) {
        if (!cmd) return;
        redoStack_.clear();
        undoStack_.push_back(std::move(cmd));
        while (undoStack_.size() > maxDepth_) {
            undoStack_.pop_front();
        }
        notify();
    }

    bool canUndo() const noexcept { return !undoStack_.empty(); }
    bool canRedo() const noexcept { return !redoStack_.empty(); }

    QString undoText() const {
        return undoStack_.empty() ? QString() : undoStack_.back()->label();
    }
    QString redoText() const {
        return redoStack_.empty() ? QString() : redoStack_.back()->label();
    }

    std::size_t undoCount() const noexcept { return undoStack_.size(); }
    std::size_t redoCount() const noexcept { return redoStack_.size(); }

    bool topUndoModifiesPixels() const noexcept {
        return !undoStack_.empty() && undoStack_.back()->modifiesPixels();
    }
    bool topRedoModifiesPixels() const noexcept {
        return !redoStack_.empty() && redoStack_.back()->modifiesPixels();
    }

    template <typename Fn>
    void forEachCommand(Fn &&fn) const {
        for (const auto &cmd : undoStack_) {
            if (cmd) fn(*cmd);
        }
        for (const auto &cmd : redoStack_) {
            if (cmd) fn(*cmd);
        }
    }

    bool undo() {
        if (undoStack_.empty()) return false;
        auto cmd = std::move(undoStack_.back());
        undoStack_.pop_back();
        cmd->undo();
        redoStack_.push_back(std::move(cmd));
        notify();
        return true;
    }

    bool redo() {
        if (redoStack_.empty()) return false;
        auto cmd = std::move(redoStack_.back());
        redoStack_.pop_back();
        cmd->redo();
        undoStack_.push_back(std::move(cmd));
        notify();
        return true;
    }

    void clear() {
        if (undoStack_.empty() && redoStack_.empty()) return;
        undoStack_.clear();
        redoStack_.clear();
        notify();
    }

    std::function<void()> onChanged;

private:
    void notify() {
        if (onChanged) onChanged();
    }

    std::size_t maxDepth_ = 25;
    std::deque<std::unique_ptr<IImageUndoCommand>> undoStack_;
    std::deque<std::unique_ptr<IImageUndoCommand>> redoStack_;
};

} // namespace ct
