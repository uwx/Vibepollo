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
                      target->ring.adapter_luid_low_part == ring_.adapter_luid_low_part &&
                      target->ring.adapter_luid_high_part == ring_.adapter_luid_high_part;
    return same ? capture_e::timeout : capture_e::reinit;
  }
}  // namespace platf::dxgi
