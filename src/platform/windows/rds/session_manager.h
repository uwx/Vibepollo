/**
 * @file src/platform/windows/rds/session_manager.h
 * @brief Windows remote sessions that stream over Sunshine's protocol.
 */
#pragma once

// standard includes
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>

// local includes
#include "src/input_sink.h"
#include "src/platform/windows/virtual_display.h"

namespace platf::rds {
  /**
   * @brief Whether an output name denotes a Windows Session rather than a display of the console.
   */
  inline bool is_rds_output(const std::string_view name) {
    return name.starts_with("rds:");
  }

  struct activation_t {
    bool ready {};
    bool retryable {};
    bool hdr {};
    std::string output;
    std::string error;
  };

  struct session_request_t {
    std::string client_uuid;
    std::string client_name;
    std::string client_address;
    int width {};
    int height {};
    int refresh_millihz {};
    std::uint64_t generation {};
    bool hdr {};
  };

  /**
   * @brief Why Windows Sessions cannot be started on this host right now, as text for the client.
   */
  std::optional<std::string> unavailable_reason();

  /**
   * @brief Connect a client to its own Windows session, or return to the one it still holds.
   * @details Blocks until the session has a display and input devices, for at most 20 seconds.
   */
  activation_t activate(const session_request_t &request);

  /**
   * @brief The client's stream ended. Its session waits 60 seconds for the client to return.
   * @param generation Ignored unless it belongs to the latest activation.
   */
  void transport_lost(std::string_view client_uuid, std::uint64_t generation);

  /**
   * @brief Disconnect a client's session now. Windows keeps it, locked.
   */
  void release(std::string_view client_uuid);

  /**
   * @brief Disconnect every session.
   */
  void shutdown();

  /**
   * @brief Set who is told when a session ends by itself: the user signed out, another client
   *        took it over, or nobody returned to it in time.
   * @details Called on a thread of its own with the client UUID and activation generation.
   */
  void on_session_ended(std::function<void(const std::string &client_uuid, std::uint64_t generation)> handler);

  bool alive(std::string_view output);

  /**
   * @brief End a session that cannot be streamed.
   */
  void fail(std::string_view output, std::string_view reason);

  /**
   * @brief A session's current display.
   */
  struct display_target_t {
    VDISPLAY::FramePushTarget ring;
    std::uint64_t binding {};  ///< Changes whenever Windows moves the connection to another session.
  };

  std::optional<display_target_t> target(std::string_view output);

  /**
   * @brief Cheap check that a display is still the one the session uses.
   */
  bool binding_current(std::string_view output, std::uint64_t binding);

  /**
   * @brief Keyboard and mouse of a session, or null when it has ended.
   */
  std::shared_ptr<input::sink_t> input_sink(std::string_view output);
}  // namespace platf::rds
