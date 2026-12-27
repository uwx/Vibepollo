/**
 * @file src/platform/windows/display_rds.h
 * @brief Capture of a Windows Session's display.
 */
#pragma once

// standard includes
#include <chrono>
#include <cstdint>
#include <optional>
#include <string>

// local includes
#include "display_frame_push.h"

namespace platf::dxgi {
  /**
   * @brief Receives frames from the display driver of another Windows session.
   * @details DXGI, WGC and desktop duplication only see this process's own session.
   */
  class display_rds_vram_t final: public display_frame_push_vram_t {
  public:
    int init(const ::video::config_t &config, const std::string &display_name, const std::optional<LUID> &required_adapter_luid);

  protected:
    capture_e on_idle(std::chrono::milliseconds idle) override;

  private:
    std::string output_name_;
    std::uint64_t binding_ {};
    VDISPLAY::FramePushTarget ring_ {};
    std::chrono::steady_clock::time_point next_target_check_ {};
  };
}  // namespace platf::dxgi
