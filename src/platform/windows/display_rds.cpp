/**
 * @file src/platform/windows/display_rds.cpp
 * @brief Capture of a Windows Session's display.
 */
// standard includes
#include <thread>

// local includes
#include "display_rds.h"
#include "misc.h"
#include "rds/session_manager.h"
#include "src/logging.h"

namespace platf::dxgi {
  using namespace std::literals;

  namespace {
    constexpr auto target_check_interval = 2s;
    // Signing in can move the connection to another session, which then has to draw first.
    constexpr auto target_wait = 3s;
  }  // namespace

  int display_rds_vram_t::init(
    const ::video::config_t &config,
    const std::string &display_name,
    const std::optional<LUID> &required_adapter_luid
  ) {
    const auto deadline = std::chrono::steady_clock::now() + target_wait;
    auto target = rds::target(display_name);
    while (!target && rds::alive(display_name) && std::chrono::steady_clock::now() < deadline) {
      std::this_thread::sleep_for(50ms);
      target = rds::target(display_name);
    }
    if (!target) {
      BOOST_LOG(debug) << "The Windows Session has no display yet."sv;
      return -1;
    }

    const LUID adapter_luid {target->ring.adapter_luid_low_part, target->ring.adapter_luid_high_part};
    if (required_adapter_luid && !adapter_luid_equal(*required_adapter_luid, adapter_luid)) {
      BOOST_LOG(error) << "The Windows Session renders on a different graphics adapter than the encoder uses."sv;
      return -1;
    }
    const auto refresh_millihz = config.framerateX100 > 0 ? config.framerateX100 * 10 : config.framerate * 1000;
    if (init_for_adapter(config, adapter_luid, static_cast<int>(target->ring.width), static_cast<int>(target->ring.height), refresh_millihz) != 0) {
      return -1;
    }

    // The remote session driver publishes either SDR BGRA8/P709 or HDR10
    // desktop content in linear scRGB FP16. Carry that state into the same
    // HDR metadata path used by console displays so the encoder selects
    // Rec. 2020/PQ and Moonlight receives matching mastering metadata.
    const bool hdr = target->ring.format == 10u && target->ring.color_space == 1u;
    captured_hdr_state = hdr;
    captured_hdr_state_valid = true;
    if (hdr) {
      captured_color_desc.ColorSpace = DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020;
      captured_color_desc.BitsPerColor = 10;
      captured_color_desc.RedPrimary[0] = 0.708f;
      captured_color_desc.RedPrimary[1] = 0.292f;
      captured_color_desc.GreenPrimary[0] = 0.170f;
      captured_color_desc.GreenPrimary[1] = 0.797f;
      captured_color_desc.BluePrimary[0] = 0.131f;
      captured_color_desc.BluePrimary[1] = 0.046f;
      captured_color_desc.WhitePoint[0] = 0.3127f;
      captured_color_desc.WhitePoint[1] = 0.3290f;
      captured_color_desc.MaxLuminance = 1000.0f;
      captured_color_desc.MaxFullFrameLuminance = 600.0f;
      captured_color_desc.MinLuminance = 0.005f;
    } else {
      captured_color_desc.ColorSpace = DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709;
      captured_color_desc.BitsPerColor = 8;
    }
    BOOST_LOG(info) << "Windows Session display capture is " << (hdr ? "HDR10 (scRGB FP16)" : "SDR P709") << '.';

    output_name_ = display_name;
    binding_ = target->binding;
    ring_ = std::move(target->ring);
    next_target_check_ = std::chrono::steady_clock::now() + target_check_interval;
    return open_ring(ring_);
  }

  capture_e display_rds_vram_t::on_idle(std::chrono::milliseconds) {
    // A still desktop produces no frames, so silence alone means nothing.
    if (!rds::binding_current(output_name_, binding_)) {
      return capture_e::reinit;
    }
    const auto now = std::chrono::steady_clock::now();
    if (now < next_target_check_) {
      return capture_e::timeout;
    }
    next_target_check_ = now + target_check_interval;
    const auto target = rds::target(output_name_);
    const bool same = target && target->binding == binding_ &&
                      target->ring.display_generation == ring_.display_generation &&
                      target->ring.width == ring_.width && target->ring.height == ring_.height &&
                      target->ring.format == ring_.format && target->ring.color_space == ring_.color_space &&
                      target->ring.adapter_luid_low_part == ring_.adapter_luid_low_part &&
                      target->ring.adapter_luid_high_part == ring_.adapter_luid_high_part;
    return same ? capture_e::timeout : capture_e::reinit;
  }
}  // namespace platf::dxgi
