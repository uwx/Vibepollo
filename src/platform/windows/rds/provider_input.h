/**
 * @file src/platform/windows/rds/provider_input.h
 * @brief Keyboard and mouse of a Windows Session.
 */
#pragma once

// standard includes
#include <memory>

// lib includes
#include <virtual_display/rds/pipe_stream.h>

// local includes
#include "src/input_sink.h"

namespace platf::rds {
  /**
   * @brief Input for the session connected through a provider pipe.
   * @details The sink keeps the pipe object alive, but writes nothing once it is closed.
   */
  [[nodiscard]] std::shared_ptr<input::sink_t> make_input_sink(std::shared_ptr<virtual_display::rds::PipeStream> pipe);
}  // namespace platf::rds
