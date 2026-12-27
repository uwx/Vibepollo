/**
 * @file tests/unit/platform/windows/test_rds_key_records.cpp
 * @brief Tests the hardware records a Windows Session receives for client input.
 */
#include "../../../tests_common.h"

#include "src/platform/windows/rds/key_records.h"

#include <utility>
#include <vector>

namespace rds = platf::rds;

namespace {
  using records_t = std::vector<std::pair<int, int>>;

  constexpr int up = 1;
  constexpr int e0 = 2;
  constexpr int e1 = 4;

  records_t records(const std::uint16_t vk, const bool release, const bool normalized = true) {
    records_t result;
    const auto keys = rds::key_records(vk, release, normalized);
    for (const auto &record : keys.view()) {
      result.emplace_back(record.make_code, record.flags);
    }
    return result;
  }
}  // namespace

TEST(RdsKeyRecords, OrdinaryKeySendsOneRecordPerTransition) {
  EXPECT_EQ(records('A', false), (records_t {{0x1E, 0}}));
  EXPECT_EQ(records('A', true), (records_t {{0x1E, up}}));
}

TEST(RdsKeyRecords, ExtendedKeysCarryTheirPrefix) {
  constexpr std::uint16_t right_control = 0xA3;
  constexpr std::uint16_t left_control = 0xA2;
  constexpr std::uint16_t arrow_up = 0x26;
  constexpr std::uint16_t volume_up = 0xAF;
  EXPECT_EQ(records(right_control, true), (records_t {{0x1D, e0 | up}}));
  EXPECT_EQ(records(left_control, false), (records_t {{0x1D, 0}}));
  // Without the prefix these would type on the numeric keypad.
  EXPECT_EQ(records(arrow_up, false), (records_t {{0x48, e0}}));
  EXPECT_EQ(records(arrow_up, false, false), (records_t {{0x48, e0}}));
  EXPECT_EQ(records(volume_up, false), (records_t {{0x30, e0}}));
}

TEST(RdsKeyRecords, PauseIsATwoRecordSequence) {
  constexpr std::uint16_t pause = 0x13;
  EXPECT_EQ(records(pause, false), (records_t {{0x1D, e1}, {0x45, 0}}));
  EXPECT_EQ(records(pause, true), (records_t {{0x1D, e1 | up}, {0x45, up}}));
}

TEST(RdsKeyRecords, KeyWithoutScancodeSendsNothing) {
  EXPECT_TRUE(records(0, false).empty());
}

TEST(RdsKeyRecords, TypedCharactersMapToUsKeys) {
  EXPECT_EQ(rds::us_key_for(L'@'), (rds::character_key_t {'2', true}));
  EXPECT_EQ(rds::us_key_for(L'a'), (rds::character_key_t {'A', false}));
  EXPECT_EQ(rds::us_key_for(L'Z'), (rds::character_key_t {'Z', true}));
  EXPECT_EQ(rds::us_key_for(L'?'), (rds::character_key_t {0xBF, true}));
  EXPECT_EQ(rds::us_key_for(L'\u00C9'), std::nullopt);
}

TEST(RdsKeyRecords, MouseButtonsUseHardwareFlags) {
  const std::vector<std::pair<int, int>> expected {{0x001, 0x002}, {0x010, 0x020}, {0x004, 0x008}, {0x040, 0x080}, {0x100, 0x200}};
  for (int button = 1; button <= 5; ++button) {
    EXPECT_EQ(rds::button_record(button, false).button_flags, expected[button - 1].first);
    EXPECT_EQ(rds::button_record(button, true).button_flags, expected[button - 1].second);
  }
}
