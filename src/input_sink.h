/**
 * @file src/input_sink.h
 * @brief Destination for the keyboard and mouse of a stream that does not control the console desktop.
 */
#pragma once

// standard includes
#include <cstdint>

// local includes
#include "platform/common.h"

namespace input {
  /**
   * @brief Receives one stream's keyboard and mouse instead of the host's own devices.
   * @details Called on the input worker, with the same arguments the matching platf functions take.
   */
  class sink_t {
  public:
    virtual ~sink_t() = default;

    virtual void move_mouse(int delta_x, int delta_y) = 0;
    virtual void abs_mouse(const platf::touch_port_t &touch_port, float x, float y) = 0;
    virtual void button_mouse(int button, bool release) = 0;
    virtual void scroll(int distance) = 0;
    virtual void hscroll(int distance) = 0;
    virtual void keyboard(std::uint16_t modcode, bool release, std::uint8_t flags) = 0;
    virtual void unicode(const char *utf8, int size) = 0;
  };
}  // namespace input
