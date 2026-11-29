/**
 * @file tests/unit/test_stream.cpp
 * @brief Test src/stream.*
 */

// test includes
#include "../tests_common.h"

// standard includes
#include <array>
#include <cstdint>
#include <cstring>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

// local includes
#include <src/network.h>

namespace stream {
  std::vector<uint8_t> concat_and_insert(uint64_t insert_size, uint64_t slice_size, const std::string_view &data1, const std::string_view &data2);
  std::optional<std::pair<std::uint16_t, std::string_view>> parse_control_packet(const ENetPacket &packet);
  std::optional<std::string_view> payload_slice(std::string_view payload, std::size_t offset, std::size_t length);
  std::optional<std::pair<std::uint16_t, std::string_view>> split_encrypted_plaintext(const std::vector<std::uint8_t> &plaintext);
  std::optional<std::pair<std::int64_t, std::int64_t>> parse_invalidate_ref_frames(std::string_view payload);
}  // namespace stream

TEST(ConcatAndInsertTests, ConcatNoInsertionTest) {
  char b1[] = {'a', 'b'};
  char b2[] = {'c', 'd', 'e'};
  auto res = stream::concat_and_insert(0, 2, std::string_view {b1, sizeof(b1)}, std::string_view {b2, sizeof(b2)});
  auto expected = std::vector<uint8_t> {'a', 'b', 'c', 'd', 'e'};
  ASSERT_EQ(res, expected);
}

TEST(ConcatAndInsertTests, ConcatLargeStrideTest) {
  char b1[] = {'a', 'b'};
  char b2[] = {'c', 'd', 'e'};
  auto res = stream::concat_and_insert(1, sizeof(b1) + sizeof(b2) + 1, std::string_view {b1, sizeof(b1)}, std::string_view {b2, sizeof(b2)});
  auto expected = std::vector<uint8_t> {0, 'a', 'b', 'c', 'd', 'e'};
  ASSERT_EQ(res, expected);
}

TEST(ConcatAndInsertTests, ConcatSmallStrideTest) {
  char b1[] = {'a', 'b'};
  char b2[] = {'c', 'd', 'e'};
  auto res = stream::concat_and_insert(1, 1, std::string_view {b1, sizeof(b1)}, std::string_view {b2, sizeof(b2)});
  auto expected = std::vector<uint8_t> {0, 'a', 0, 'b', 0, 'c', 0, 'd', 0, 'e'};
  ASSERT_EQ(res, expected);
}

TEST(ControlPacketTests, RejectsZeroLengthPacket) {
  net::packet_t packet {enet_packet_create(nullptr, 0, 0)};

  ASSERT_NE(packet, nullptr);
  EXPECT_EQ(packet->data, nullptr);
  EXPECT_EQ(stream::parse_control_packet(*packet), std::nullopt);
}

TEST(ControlPacketTests, RejectsOneBytePacket) {
  const std::uint8_t data {0x06};
  net::packet_t packet {enet_packet_create(&data, sizeof(data), 0)};

  ASSERT_NE(packet, nullptr);
  EXPECT_EQ(stream::parse_control_packet(*packet), std::nullopt);
}

TEST(ControlPacketTests, AcceptsTypeWithoutPayload) {
  const std::array<std::uint8_t, 2> data {0x06, 0x02};
  net::packet_t packet {enet_packet_create(data.data(), data.size(), 0)};

  ASSERT_NE(packet, nullptr);
  auto message = stream::parse_control_packet(*packet);
  ASSERT_TRUE(message);
  EXPECT_EQ(message->first, 0x0206);
  EXPECT_TRUE(message->second.empty());
}

TEST(ControlPacketTests, AcceptsTypeAndPayload) {
  const std::array<std::uint8_t, 5> data {0x06, 0x02, 'a', 'b', 'c'};
  net::packet_t packet {enet_packet_create(data.data(), data.size(), 0)};

  ASSERT_NE(packet, nullptr);
  auto message = stream::parse_control_packet(*packet);
  ASSERT_TRUE(message);
  EXPECT_EQ(message->first, 0x0206);
  EXPECT_EQ(message->second, "abc");
}

TEST(ControlPacketTests, PayloadSliceStaysInsideThePayload) {
  const std::string_view payload {"0123456789"};
  EXPECT_EQ(stream::payload_slice(payload, 6, 4), "6789");
  EXPECT_EQ(stream::payload_slice(payload, 10, 0), "");
  EXPECT_FALSE(stream::payload_slice(payload, 6, 5));
  EXPECT_FALSE(stream::payload_slice(payload, 11, 0));
  // A client-supplied length close to SIZE_MAX must not wrap around
  EXPECT_FALSE(stream::payload_slice(payload, 6, static_cast<std::size_t>(-2)));
}

TEST(ControlPacketTests, EncryptedPlaintextNeedsTypeAndLength) {
  EXPECT_FALSE(stream::split_encrypted_plaintext({}));
  EXPECT_FALSE(stream::split_encrypted_plaintext({0x02, 0x55, 0x00}));

  const auto empty = stream::split_encrypted_plaintext({0x02, 0x55, 0x00, 0x00});
  ASSERT_TRUE(empty);
  EXPECT_EQ(empty->first, 0x5502);
  EXPECT_TRUE(empty->second.empty());

  const std::vector<std::uint8_t> plaintext {0x02, 0x55, 0x02, 0x00, 'h', 'i'};
  const auto message = stream::split_encrypted_plaintext(plaintext);
  ASSERT_TRUE(message);
  EXPECT_EQ(message->first, 0x5502);
  EXPECT_EQ(message->second, "hi");
}

TEST(ControlPacketTests, InvalidateRefFramesNeedsSixteenBytes) {
  // Odd offset: the parse must not depend on alignment
  std::array<char, 17> buffer {};
  const std::int64_t frames[2] {41, 43};
  std::memcpy(buffer.data() + 1, frames, sizeof(frames));

  const auto range = stream::parse_invalidate_ref_frames({buffer.data() + 1, 16});
  ASSERT_TRUE(range);
  EXPECT_EQ(range->first, 41);
  EXPECT_EQ(range->second, 43);

  EXPECT_FALSE(stream::parse_invalidate_ref_frames({buffer.data() + 1, 15}));
  EXPECT_FALSE(stream::parse_invalidate_ref_frames({}));
}
