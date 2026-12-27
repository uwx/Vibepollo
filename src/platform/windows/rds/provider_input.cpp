/**
 * @file src/platform/windows/rds/provider_input.cpp
 * @brief Keyboard and mouse of a Windows Session.
 */
// standard includes
#include <algorithm>
#include <cmath>
#include <limits>
#include <string>

// platform includes
#include <winsock2.h>
#include <Windows.h>

// lib includes
extern "C" {
#include <moonlight-common-c/src/Limelight.h>
}

// local includes
#include "key_records.h"
#include "provider_input.h"
#include "src/logging.h"
#include "src/platform/windows/utf_utils.h"

namespace platf::rds {
  namespace wire = virtual_display::rds;

  namespace {
    // MOUSE_INPUT_DATA flags (ntddmou.h)
    constexpr std::uint16_t mouse_absolute_desktop = 1 | 2;
    constexpr std::uint16_t mouse_wheel = 0x0400;
    constexpr std::uint16_t mouse_hwheel = 0x0800;

    class provider_input_t final: public input::sink_t {
    public:
      explicit provider_input_t(std::shared_ptr<wire::PipeStream> pipe):
          pipe_ {std::move(pipe)} {
      }

      void move_mouse(const int delta_x, const int delta_y) override {
        wire::MouseMessage record {};
        record.x = delta_x;
        record.y = delta_y;
        send(record);
      }

      void abs_mouse(const touch_port_t &touch_port, const float x, const float y) override {
        if (touch_port.width <= 0 || touch_port.height <= 0) {
          return;
        }
        // The display is its session's whole desktop, so its offset is zero.
        const auto scale = [](const float value, const int extent) {
          return static_cast<std::int32_t>(std::clamp(std::lround(value * 65535.0f / static_cast<float>(extent)), 0L, 65535L));
        };
        wire::MouseMessage record {};
        record.flags = mouse_absolute_desktop;
        record.x = scale(x, touch_port.width);
        record.y = scale(y, touch_port.height);
        send(record);
      }

      void button_mouse(const int button, const bool release) override {
        send(button_record(button, release));
      }

      void scroll(const int distance) override {
        send_wheel(mouse_wheel, distance);
      }

      void hscroll(const int distance) override {
        send_wheel(mouse_hwheel, distance);
      }

      void keyboard(const std::uint16_t modcode, const bool release, const std::uint8_t flags) override {
        send(key_records(modcode, release, !(flags & SS_KBE_FLAG_NON_NORMALIZED)));
      }

      void unicode(const char *utf8, const int size) override {
        if (size <= 0) {
          return;
        }
        for (const auto character : utf_utils::from_utf8(std::string {utf8, static_cast<std::size_t>(size)})) {
          const auto key = us_key_for(character);
          if (!key) {
            if (!warned_) {
              warned_ = true;
              BOOST_LOG(warning) << "Windows Session ignored typed text that a US keyboard cannot produce."sv;
            }
            continue;
          }
          if (key->shift) {
            send(key_records(VK_LSHIFT, false, true));
          }
          send(key_records(key->vk, false, true));
          send(key_records(key->vk, true, true));
          if (key->shift) {
            send(key_records(VK_LSHIFT, true, true));
          }
        }
      }

    private:
      void send(const key_records_t &keys) {
        for (const auto &record : keys.view()) {
          (void) pipe_->write(wire::encode(wire::MessageType::Key, record));
        }
      }

      void send(const wire::MouseMessage &record) {
        (void) pipe_->write(wire::encode(wire::MessageType::Mouse, record));
      }

      void send_wheel(const std::uint16_t button_flags, const int distance) {
        wire::MouseMessage record {};
        record.button_flags = button_flags;
        record.button_data = static_cast<std::int16_t>(std::clamp<int>(
          distance,
          std::numeric_limits<std::int16_t>::min(),
          std::numeric_limits<std::int16_t>::max()
        ));
        send(record);
      }

      std::shared_ptr<wire::PipeStream> pipe_;
      bool warned_ {};
    };
  }  // namespace

  std::shared_ptr<input::sink_t> make_input_sink(std::shared_ptr<wire::PipeStream> pipe) {
    return std::make_shared<provider_input_t>(std::move(pipe));
  }
}  // namespace platf::rds
