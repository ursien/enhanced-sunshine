/**
 * @file src/split/endpoint.h
 * @brief Endpoint role: the GameStream side of a stream whose capture runs in a replaceable source.
 *
 * The endpoint owns the client's connection (HTTPS, RTSP, control, video and audio sockets, ciphers,
 * sequence numbers and the frame counter). It never captures, encodes or injects input. The Hydra
 * service attaches one source at a time over the attach channel; replacing the source does not touch
 * the client's connection.
 */
#pragma once

// standard includes
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

// local includes
#include "src/rtsp.h"  // stream.h uses rtsp_stream::launch_session_t
#include "src/stream.h"
#include "src/thread_safe.h"

namespace split {

  /// True when this process runs as an endpoint (conf `split_role = endpoint`).
  bool endpoint();

  /// True when this process runs as a source (`--source <pipe>`).
  bool source();

  /**
   * @brief Start the attach channel (conf `split_attach_pipe`): connect, and reconnect whenever it
   *        breaks, for the life of the process.
   */
  void endpoint_init();

  /**
   * @brief Wait until a source has reported its encoder capabilities.
   *
   * The endpoint opens its listeners only after this, so serverinfo and RTSP always answer with a real
   * source's capabilities.
   * @return false when the service sent END or the process is shutting down first.
   */
  bool wait_for_caps();

  /// The listeners are open; tell the service.
  void endpoint_listening();

  /**
   * @brief A client session is streaming; route it to the attached source (and to later ones).
   *
   * @param channel_data The session pointer that tags its packets.
   * @param mail The session's own mail (hdr and gamepad feedback land there).
   * @param config The session's negotiated stream config.
   * @param input_session_id The client's stable input identity.
   * @param stop Ends the session (END from the service). Called with the endpoint's lock held, while the session is alive.
   */
  void session_started(void *channel_data, safe::mail_t mail, const stream::config_t &config, const std::string &input_session_id, std::function<void()> stop);

  /// The session's video thread is ending.
  void session_ended(void *channel_data);

  /// Client control messages, in the endpoint's frame numbers.
  void on_idr(void *channel_data);
  void on_rfi(void *channel_data, std::int64_t first, std::int64_t last);
  void on_input(void *channel_data, std::vector<std::uint8_t> &&packet);
}  // namespace split
