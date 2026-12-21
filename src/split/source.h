/**
 * @file src/split/source.h
 * @brief Source role entry point.
 */
#pragma once

// standard includes
#include <atomic>

namespace split {
  /**
   * @brief Tracks whether the source must re-run `video::probe_encoders()` before starting capture.
   *
   * `main()` already probes encoders right before `source_main()`, so an initial `START` skips a
   * redundant probe. `RETARGET_SOURCE` or an unexpected capture exit marks a re-probe needed, and
   * a failed re-probe leaves it marked so a later `START` retries.
   */
  class probe_gate_t {
  public:
    void mark_needed() {
      needed_.store(true, std::memory_order_release);
    }

    bool needed() const {
      return needed_.load(std::memory_order_acquire);
    }

    /// @return true when ready to capture (no re-probe needed, or `probe()` returned 0).
    template<class ProbeFn>
    bool ensure_probed(ProbeFn &&probe) {
      if (!needed_.exchange(false, std::memory_order_acq_rel)) {
        return true;
      }
      if (probe() == 0) {
        return true;
      }
      needed_.store(true, std::memory_order_release);
      return false;
    }

  private:
    std::atomic_bool needed_ {false};
  };

  /**
   * @brief Serve one source link (`--source <pipe name>`) until the endpoint ends it or the process
   *        shuts down.
   *
   * Runs after a worker's normal start-up (display, encoder probe, input), in place of its listeners.
   * @return The process exit code.
   */
  int source_main();
}  // namespace split
