/**
 * @file src/platform/windows/rds/key_records.h
 * @brief Translates client input into the hardware records a Windows Session's devices report.
 */
#pragma once

// standard includes
#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>

// lib includes
#include <virtual_display/rds/provider_protocol.h>

namespace platf::rds {
  /**
   * @brief The one or two scancode records of a single key transition.
   */
  struct key_records_t {
    std::array<virtual_display::rds::KeyMessage, 2> records {};
    std::size_t count {};

    [[nodiscard]] std::span<const virtual_display::rds::KeyMessage> view() const {
      return {records.data(), count};
    }
  };

  /**
   * @brief Scancodes for a virtual key.
   * @param normalized Whether the client already mapped the key to the US layout. Otherwise the
   *                   host's current layout decides.
   * @return No records when the key has no scancode.
   */
  [[nodiscard]] key_records_t key_records(std::uint16_t vk, bool release, bool normalized);

  struct character_key_t {
    std::uint8_t vk {};
    bool shift {};

    bool operator==(const character_key_t &) const = default;
  };

  /**
   * @brief The US-layout key that types a character, or nullopt when no single key does.
   */
  [[nodiscard]] std::optional<character_key_t> us_key_for(wchar_t character);

  /**
   * @brief Button transition record, with moonlight's button numbers (1 left, 2 middle, 3 right, 4, 5).
   */
  [[nodiscard]] virtual_display::rds::MouseMessage button_record(int button, bool release);
}  // namespace platf::rds
