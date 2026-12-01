#include "graph/runtime/queue.h"

namespace graph {
CancellationToken::CancellationToken()
  : state_(std::make_shared<State>())
{}

void CancellationToken::Cancel() noexcept
{
  if (state_->cancelled.exchange(true)) return;
  std::vector<std::shared_ptr<State::CallbackSlot>> callbacks;
  {
    std::lock_guard<std::mutex> lock(state_->mutex);
    for (const auto& callback : state_->callbacks)
      callbacks.push_back(callback.second);
  }
  for (const auto& slot : callbacks) {
    std::lock_guard<std::mutex> lock(slot->mutex);
    if (slot->active) slot->callback();
  }
}

bool CancellationToken::IsCancelled() const noexcept
{
  return state_->cancelled.load();
}

std::uint64_t CancellationToken::RegisterCallback(
  std::function<void()> callback) const
{
  std::uint64_t callback_id = 0;
  {
    std::lock_guard<std::mutex> lock(state_->mutex);
    if (!state_->cancelled.load()) {
      callback_id = state_->next_callback_id++;
      auto slot    = std::make_shared<State::CallbackSlot>();
      slot->callback = callback;
      state_->callbacks.emplace(callback_id, std::move(slot));
    }
  }
  // Cancel may have happened before this waiter registered.  Notify once in
  // that case so an already-cancelled token never leaves a new wait asleep.
  if (callback_id == 0) callback();
  return callback_id;
}

void CancellationToken::UnregisterCallback(std::uint64_t callback_id) const
{
  std::shared_ptr<State::CallbackSlot> slot;
  {
    std::lock_guard<std::mutex> lock(state_->mutex);
    const auto                  iterator = state_->callbacks.find(callback_id);
    if (iterator == state_->callbacks.end()) return;
    slot = iterator->second;
    state_->callbacks.erase(iterator);
  }
  std::lock_guard<std::mutex> lock(slot->mutex);
  slot->active = false;
}

}  // namespace graph
