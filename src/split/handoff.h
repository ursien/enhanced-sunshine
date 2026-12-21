/**
 * @file src/split/handoff.h
 * @brief IDR-gated make-before-break attachment slot tracker for split::endpoint (Hydra patch 0006).
 */
#pragma once

// standard includes
#include <cstdint>
#include <memory>
#include <utility>

namespace split {

  /**
   * @brief Tracks the active (`current`) and warming (`pending`) source attachments on a split endpoint.
   *
   * When a replacement source attaches while `current` is already delivering a live session
   * (same-seat make-before-break, e.g. Clone <-> Extra), `current` continues delivering video,
   * audio and input until `pending` produces its first IDR frame. At that moment `promote_pending()`
   * swaps `pending` into `current` atomically and returns the superseded source to release (`STOP`),
   * cutting same-seat picture interruption from seconds to ~1 frame.
   *
   * Cross-seat transfers, sign-out and Turn Off send `DETACH` first (`current` is cleared before the
   * next `ATTACH`), so strict seat isolation is preserved with zero overlap.
   */
  template<class Attachment>
  class handoff_slots_t {
  public:
    struct drop_result_t {
      bool matched = false;
      bool was_pending = false;
      bool promoted_pending = false;
      std::shared_ptr<Attachment> dropped;
    };

    std::shared_ptr<Attachment> current;
    std::shared_ptr<Attachment> pending;

    bool is_current(const std::shared_ptr<Attachment> &a) const {
      return a && current == a;
    }

    bool is_pending(const std::shared_ptr<Attachment> &a) const {
      return a && pending == a;
    }

    std::uint64_t reported_epoch() const {
      if (pending) {
        return pending->epoch;
      }
      return current ? current->epoch : 0;
    }

    /**
     * @brief Attach `incoming`. Returns up to two superseded attachments that the caller must release.
     */
    std::pair<std::shared_ptr<Attachment>, std::shared_ptr<Attachment>> attach(
      std::shared_ptr<Attachment> incoming,
      bool hold_current_until_idr
    ) {
      if (hold_current_until_idr && current) {
        auto old_pending = std::exchange(pending, std::move(incoming));
        return {std::move(old_pending), nullptr};
      }
      auto old_pending = std::exchange(pending, nullptr);
      auto old_current = std::exchange(current, std::move(incoming));
      return {std::move(old_pending), std::move(old_current)};
    }

    /**
     * @brief Atomically promote `a` from `pending` to `current` when its first IDR arrives.
     * @return The superseded `current` attachment to release, or null if `a` is not `pending`.
     */
    std::shared_ptr<Attachment> promote_pending(const std::shared_ptr<Attachment> &a) {
      if (!a || pending != a) {
        return nullptr;
      }
      pending.reset();
      return std::exchange(current, a);
    }

    /**
     * @brief Promote any `pending` attachment to `current` (used on session start/end boundaries).
     * @return The superseded `current` attachment to release, or null if there was no `pending`.
     */
    std::shared_ptr<Attachment> promote_pending_if_any() {
      if (!pending) {
        return nullptr;
      }
      return std::exchange(current, std::exchange(pending, nullptr));
    }

    /**
     * @brief Remove `a` after STOPPED or link EOF.
     *
     * If `current` drops while `pending` is warming, `pending` is promoted to `current` so the
     * in-flight replacement continues without falsely telling the service no source exists.
     */
    drop_result_t drop(const std::shared_ptr<Attachment> &a) {
      if (!a) {
        return {};
      }
      if (pending == a) {
        pending.reset();
        return {true, true, false, a};
      }
      if (current == a) {
        current = std::exchange(pending, nullptr);
        return {true, false, current != nullptr, a};
      }
      return {};
    }

    /**
     * @brief Detach whichever slot matches `epoch`.
     * @return The detached attachment to release, or null if neither slot matched.
     */
    std::shared_ptr<Attachment> detach_by_epoch(std::uint64_t epoch) {
      if (pending && pending->epoch == epoch) {
        return std::exchange(pending, nullptr);
      }
      if (current && current->epoch == epoch) {
        return std::exchange(current, std::exchange(pending, nullptr));
      }
      return nullptr;
    }

    std::shared_ptr<Attachment> find_by_epoch(std::uint64_t epoch) const {
      if (current && current->epoch == epoch) {
        return current;
      }
      if (pending && pending->epoch == epoch) {
        return pending;
      }
      return nullptr;
    }

    std::pair<std::shared_ptr<Attachment>, std::shared_ptr<Attachment>> clear_all() {
      return {std::exchange(pending, nullptr), std::exchange(current, nullptr)};
    }
  };

}  // namespace split
