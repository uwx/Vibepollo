/**
 * @file src/platform/windows/rds/key_records.cpp
 * @brief Translates client input into the hardware records a Windows Session's devices report.
 */
// standard includes
#include <string_view>

// platform includes
#include <Windows.h>

// local includes
#include "key_records.h"
#include "src/platform/windows/keylayout.h"

namespace platf::rds {
  namespace wire = virtual_display::rds;

  namespace {
    // KEYBOARD_INPUT_DATA flags (ntddkbd.h)
    constexpr std::uint16_t key_break = 1;
    constexpr std::uint16_t key_e0 = 2;
    constexpr std::uint16_t key_e1 = 4;
  }  // namespace

  key_records_t key_records(const std::uint16_t vk, const bool release, const bool normalized) {
    const std::uint16_t transition = release ? key_break : 0;
    if (vk == VK_PAUSE) {
      // The only key whose scancode is two codes long.
      return {
        {wire::KeyMessage {0x1D, static_cast<std::uint16_t>(key_e1 | transition)}, wire::KeyMessage {0x45, transition}},
        2,
      };
    }

    std::uint16_t make = normalized ? VK_TO_SCANCODE_MAP[vk & 0xFF] : 0;
    // The normalized table stores only make codes. Multimedia keys use E0,
    // including the volume keys that otherwise collide with ordinary keys.
    std::uint16_t prefix = (is_extended_vk(vk) || (vk >= VK_VOLUME_MUTE && vk <= VK_VOLUME_UP)) ? key_e0 : 0;
    if (!make) {
      // The table has no media keys either; Windows reports their prefix.
      const auto scan = MapVirtualKeyW(vk, MAPVK_VK_TO_VSC_EX);
      make = scan & 0xFF;
      if ((scan & 0xFF00) == 0xE000) {
        prefix = key_e0;
      } else if ((scan & 0xFF00) == 0xE100) {
        prefix = key_e1;
      }
    }
    if (!make) {
      return {};
    }
    return {{wire::KeyMessage {make, static_cast<std::uint16_t>(prefix | transition)}}, 1};
  }

  std::optional<character_key_t> us_key_for(const wchar_t character) {
    if (character >= L'a' && character <= L'z') {
      return character_key_t {static_cast<std::uint8_t>(character - L'a' + 'A'), false};
    }
    if (character >= L'A' && character <= L'Z') {
      return character_key_t {static_cast<std::uint8_t>(character), true};
    }
    if (character >= L'0' && character <= L'9') {
      return character_key_t {static_cast<std::uint8_t>(character), false};
    }
    switch (character) {
      case L' ':
        return character_key_t {VK_SPACE, false};
      case L'\r':
      case L'\n':
        return character_key_t {VK_RETURN, false};
      case L'\t':
        return character_key_t {VK_TAB, false};
      case L'\b':
        return character_key_t {VK_BACK, false};
      default:
        break;
    }

    using namespace std::literals;
    constexpr auto shifted_digits = L")!@#$%^&*("sv;
    if (const auto digit = shifted_digits.find(character); digit != shifted_digits.npos) {
      return character_key_t {static_cast<std::uint8_t>('0' + digit), true};
    }
    constexpr auto plain = L"`-=[]\\;',./"sv;
    constexpr auto shifted = L"~_+{}|:\"<>?"sv;
    constexpr std::array<std::uint8_t, plain.size()> keys {
      VK_OEM_3,
      VK_OEM_MINUS,
      VK_OEM_PLUS,
      VK_OEM_4,
      VK_OEM_6,
      VK_OEM_5,
      VK_OEM_1,
      VK_OEM_7,
      VK_OEM_COMMA,
      VK_OEM_PERIOD,
      VK_OEM_2,
    };
    static_assert(plain.size() == shifted.size());
    if (const auto index = plain.find(character); index != plain.npos) {
      return character_key_t {keys[index], false};
    }
    if (const auto index = shifted.find(character); index != shifted.npos) {
      return character_key_t {keys[index], true};
    }
    return std::nullopt;
  }

  wire::MouseMessage button_record(const int button, const bool release) {
    // MOUSE_INPUT_DATA button flags (ntddmou.h): each button's down flag, with its up flag next to it.
    std::uint16_t down = 0;
    switch (button) {
      case 1:
        down = 0x0001;
        break;
      case 2:
        down = 0x0010;
        break;
      case 3:
        down = 0x0004;
        break;
      case 4:
        down = 0x0040;
        break;
      default:
        down = 0x0100;
        break;
    }
    wire::MouseMessage record {};
    record.button_flags = static_cast<std::uint16_t>(release ? down << 1 : down);
    return record;
  }
}  // namespace platf::rds
