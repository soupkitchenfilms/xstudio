// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "annotation.hpp"
#include "xstudio/media/media.hpp"

namespace xstudio::ui::viewport {

class UndoableAction {

  public:
    UndoableAction()          = default;
    virtual ~UndoableAction() = default;

    virtual bool redo(Annotation **annotation) = 0;
    virtual bool undo(Annotation **annotation) = 0;

    bool __redo(Annotation **annotation) {
        return redo(annotation) && (!concat_action_ || concat_action_->__redo(annotation));
    }

    bool __undo(Annotation **annotation) {
        return (!concat_action_ || concat_action_->__undo(annotation)) && undo(annotation);
    }

    // we can use this to chain together a number of undo/redo-ables
    // into a single undo/redo (from the user perspective)
    std::unique_ptr<UndoableAction> concat_action_;

    bool removed_bookmark = false;
    media::AVFrameID frame;
};
typedef std::unique_ptr<UndoableAction> UndoableActionPtr;

class UndoRedoList : public std::vector<std::pair<UndoableActionPtr, utility::Uuid>> {
  public:
    // using std::vector<std::pair<UndoableActionPtr, utility::Uuid>> = Base;

    UndoRedoList() { position_ = rbegin(); }

    void add_action(UndoableAction *action, const utility::Uuid bookmark_id) {

        // if some undos have been done, our position in the history is
        // not at the 'head'. Erase the redoable items between our positino
        // in the history and the head
        auto d = std::distance(rbegin(), position_);
        while (d > 0) {
            pop_back();
            d--;
        }

        emplace_back(std::make_pair(UndoableActionPtr(action), bookmark_id));
        position_ = rbegin();
    }

    utility::Uuid get_bookmark_id_for_next_undo() const {
        if (position_ == rend())
            return {};
        return (*position_).second;
    }

    utility::Uuid get_bookmark_id_for_next_redo() const {
        if (position_ == rbegin())
            return {};
        auto p = position_;
        p--;
        return (*p).second;
    }

    void step_forward() {
        if (position_ != rbegin())
            position_--;
    }

    void step_backward() {
        if (position_ != rend())
            position_++;
    }

    UndoableAction *get_next_redo() {
        if (position_ == rbegin())
            return nullptr;
        return std::prev(position_)->first.get();
    }

    UndoableAction *get_next_undo() {
        if (position_ == rend())
            return nullptr;
        return position_->first.get();
    }


  private:
    reverse_iterator position_;
};
typedef std::unique_ptr<UndoRedoList> UndoRedoListPtr;

class PerUserUndoRedo : private std::map<utility::Uuid, UndoRedoListPtr> {
  public:
    PerUserUndoRedo() = default;

    utility::Uuid get_bookmark_id_for_next_undo(const utility::Uuid &user_id) {
        return user_undo_history(user_id).get_bookmark_id_for_next_undo();
    }

    utility::Uuid get_bookmark_id_for_next_redo(const utility::Uuid &user_id) {
        return user_undo_history(user_id).get_bookmark_id_for_next_redo();
    }

    void record(const utility::Uuid &user, const utility::Uuid &id,
                const media::AVFrameID &frame, UndoableActionPtr action) {
        action->frame = frame;
        user_undo_history(user).add_action(action.release(), id);
    }

    template <class Visible, class Save>
    bool apply(const utility::Uuid &user, bool redo, Annotation **annotation, Visible visible, Save save) {
        auto &history = user_undo_history(user);
        auto action = redo ? history.get_next_redo() : history.get_next_undo();
        if (!action || !visible(action->frame))
            return false;
        action->removed_bookmark = false;
        if (!(redo ? action->__redo(annotation) : action->__undo(annotation)))
            return false;
        if (!save(action->removed_bookmark))
            return false;
        if (redo)
            history.step_forward();
        else
            history.step_backward();
        return true;
    }

  private:
    UndoRedoList &user_undo_history(const utility::Uuid &user_id) {
        if (find(user_id) == end()) {
            (*this)[user_id].reset(new UndoRedoList());
        }
        return *((*this)[user_id]);
    }
};

class AddStroke : public UndoableAction {

  public:
    AddStroke(const canvas::Stroke &stroke) : stroke_{stroke} {}
    bool redo(Annotation **annotation) override;
    bool undo(Annotation **annotation) override;
    canvas::Stroke stroke_;
};

class ModifyOrAddCaption : public UndoableAction {

  public:
    ModifyOrAddCaption(const canvas::Caption &caption) : caption_{caption} {}
    bool redo(Annotation **annotation) override;
    bool undo(Annotation **annotation) override;
    canvas::Caption caption_, original_caption_;
};

class DeleteCaption : public UndoableAction {

  public:
    DeleteCaption(const utility::Uuid &caption_id) : caption_id_{caption_id} {}
    bool redo(Annotation **annotation) override;
    bool undo(Annotation **annotation) override;
    utility::Uuid caption_id_;
    canvas::Caption caption_;
    size_t caption_idx_ = 0;
};


} // namespace xstudio::ui::viewport
