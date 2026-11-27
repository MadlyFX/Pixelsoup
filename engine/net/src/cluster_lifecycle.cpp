#include <mediaserver/net/cluster_lifecycle.hpp>

#include <mediaserver/core/sha256.hpp>

#include <mediaserver/net/tcp_framed_stream.hpp>

#include "socket_readiness.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <limits>
#include <mutex>
#include <new>
#include <span>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <asio/io_context.hpp>

#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#include <Windows.h>
#include <bcrypt.h>
#elif defined(__linux__)
#include <cerrno>
#include <sys/random.h>
#elif defined(__APPLE__) || defined(__FreeBSD__) || defined(__OpenBSD__) || \
    defined(__NetBSD__)
#include <cstdlib>
#endif

namespace mediaserver::net {
namespace {

constexpr std::size_t prefix_bytes = 4U;
constexpr std::size_t digest_bytes = 32U;
constexpr std::size_t nonce_bytes = 32U;
constexpr std::size_t max_lifecycle_message_bytes = 512U;
constexpr std::size_t max_status_text_bytes = 160U;
constexpr std::uint8_t protocol_version = 1U;
constexpr std::array<std::byte, 4U> protocol_magic{
    std::byte{'M'}, std::byte{'S'}, std::byte{'L'}, std::byte{'C'}};
constexpr std::uint8_t challenge_kind = 1U;
constexpr std::uint8_t request_kind = 2U;
constexpr std::uint8_t response_kind = 3U;
constexpr std::uint8_t machine_info_request_kind = 4U;
constexpr std::uint8_t machine_info_response_kind = 5U;
constexpr std::uint8_t asset_readiness_request_kind = 6U;
constexpr std::uint8_t asset_readiness_response_kind = 7U;
constexpr std::uint8_t sync_status_request_kind = 8U;
constexpr std::uint8_t sync_status_response_kind = 9U;
constexpr std::uint8_t node_log_request_kind = 10U;
constexpr std::uint8_t node_log_response_kind = 11U;
constexpr std::string_view request_domain{"media-server lifecycle request v1"};
constexpr std::string_view response_domain{"media-server lifecycle response v1"};
constexpr std::string_view machine_info_request_domain{
    "media-server machine info request v1"};
constexpr std::string_view machine_info_response_domain{
    "media-server machine info response v1"};
constexpr std::string_view asset_readiness_request_domain{
    "media-server asset readiness request v2"};
constexpr std::string_view asset_readiness_response_domain{
    "media-server asset readiness response v2"};
constexpr std::string_view sync_status_request_domain{
    "media-server sync status request v1"};
constexpr std::string_view sync_status_response_domain{
    "media-server sync status response v1"};
constexpr std::string_view node_log_request_domain{
    "media-server node log request v1"};
constexpr std::string_view node_log_response_domain{
    "media-server node log response v1"};
// Backoff after an accept error, not a polling period for the idle case.
constexpr auto accept_poll_interval = std::chrono::milliseconds{2};

// An upper bound on one wait for a pending connection. It only bounds how long
// stop() waits for the accept loop to notice; closing the acceptor ends the
// wait anyway.
constexpr auto accept_wait_slice = std::chrono::milliseconds{20};
constexpr auto connect_poll_interval = std::chrono::milliseconds{2};

[[nodiscard]] bool valid_secret(std::string_view secret) noexcept {
    return secret.size() >= 32U && secret.size() <= 256U;
}

[[nodiscard]] bool continuation(unsigned char value) noexcept {
    return (value & 0xC0U) == 0x80U;
}

// Protocol text is displayed to an operator. Strict UTF-8 keeps every decoder
// in agreement, while rejecting C0/C1 controls prevents a compromised agent
// from injecting terminal/UI control text into diagnostics.
[[nodiscard]] bool valid_operator_text(std::string_view value) noexcept {
    std::size_t offset{};
    while (offset < value.size()) {
        const auto first = static_cast<unsigned char>(value[offset]);
        std::uint32_t codepoint{};
        std::size_t length{};
        if (first <= 0x7FU) {
            codepoint = first;
            length = 1U;
        } else if (first >= 0xC2U && first <= 0xDFU) {
            if (offset + 1U >= value.size()) {
                return false;
            }
            const auto second = static_cast<unsigned char>(value[offset + 1U]);
            if (!continuation(second)) {
                return false;
            }
            codepoint = (static_cast<std::uint32_t>(first & 0x1FU) << 6U) |
                        static_cast<std::uint32_t>(second & 0x3FU);
            length = 2U;
        } else if (first >= 0xE0U && first <= 0xEFU) {
            if (offset + 2U >= value.size()) {
                return false;
            }
            const auto second = static_cast<unsigned char>(value[offset + 1U]);
            const auto third = static_cast<unsigned char>(value[offset + 2U]);
            if (!continuation(second) || !continuation(third) ||
                (first == 0xE0U && second < 0xA0U) ||
                (first == 0xEDU && second >= 0xA0U)) {
                return false;
            }
            codepoint = (static_cast<std::uint32_t>(first & 0x0FU) << 12U) |
                        (static_cast<std::uint32_t>(second & 0x3FU) << 6U) |
                        static_cast<std::uint32_t>(third & 0x3FU);
            length = 3U;
        } else if (first >= 0xF0U && first <= 0xF4U) {
            if (offset + 3U >= value.size()) {
                return false;
            }
            const auto second = static_cast<unsigned char>(value[offset + 1U]);
            const auto third = static_cast<unsigned char>(value[offset + 2U]);
            const auto fourth = static_cast<unsigned char>(value[offset + 3U]);
            if (!continuation(second) || !continuation(third) ||
                !continuation(fourth) ||
                (first == 0xF0U && second < 0x90U) ||
                (first == 0xF4U && second >= 0x90U)) {
                return false;
            }
            codepoint = (static_cast<std::uint32_t>(first & 0x07U) << 18U) |
                        (static_cast<std::uint32_t>(second & 0x3FU) << 12U) |
                        (static_cast<std::uint32_t>(third & 0x3FU) << 6U) |
                        static_cast<std::uint32_t>(fourth & 0x3FU);
            length = 4U;
        } else {
            return false;
        }
        if (codepoint <= 0x1FU ||
            (codepoint >= 0x7FU && codepoint <= 0x9FU)) {
            return false;
        }
        offset += length;
    }
    return true;
}

void truncate_utf8(std::string& value, std::size_t maximum,
                   bool& truncated) noexcept {
    if (value.size() <= maximum) {
        return;
    }
    std::size_t cut = maximum;
    while (cut > 0U &&
           continuation(static_cast<unsigned char>(value[cut]))) {
        --cut;
    }
    value.resize(cut);
    truncated = true;
}

// Log text is arbitrary process output. Rather than failing a whole reply
// over one stray byte, each character that valid_operator_text would reject
// is replaced: a tab with a space, anything else with '?'.
[[nodiscard]] std::string sanitized_operator_text(std::string_view value) {
    std::string output;
    output.reserve(value.size());
    std::size_t offset{};
    while (offset < value.size()) {
        const auto first = static_cast<unsigned char>(value[offset]);
        const std::size_t length = first <= 0x7FU ? 1U
            : first >= 0xF0U                      ? 4U
            : first >= 0xE0U                      ? 3U
                                                  : 2U;
        if (offset + length <= value.size() &&
            valid_operator_text(value.substr(offset, length))) {
            output.append(value.substr(offset, length));
            offset += length;
            continue;
        }
        output.push_back(first == '\t' ? ' ' : '?');
        ++offset;
    }
    return output;
}

void put_u16(std::vector<std::byte>& output, std::uint16_t value) {
    output.push_back(static_cast<std::byte>(value & 0xffU));
    output.push_back(static_cast<std::byte>((value >> 8U) & 0xffU));
}

void put_u32(std::vector<std::byte>& output, std::uint32_t value) {
    for (std::uint32_t shift = 0U; shift < 32U; shift += 8U) {
        output.push_back(
            static_cast<std::byte>((value >> shift) & 0xffU));
    }
}

void put_u64(std::vector<std::byte>& output, std::uint64_t value) {
    for (std::uint32_t shift = 0U; shift < 64U; shift += 8U) {
        output.push_back(
            static_cast<std::byte>((value >> shift) & 0xffU));
    }
}

[[nodiscard]] std::uint16_t get_u16(std::span<const std::byte> input,
                                    std::size_t offset) noexcept {
    return static_cast<std::uint16_t>(
        std::to_integer<std::uint8_t>(input[offset])) |
        static_cast<std::uint16_t>(
            static_cast<std::uint16_t>(
                std::to_integer<std::uint8_t>(input[offset + 1U]))
            << 8U);
}

[[nodiscard]] std::uint32_t get_u32(std::span<const std::byte> input,
                                    std::size_t offset) noexcept {
    std::uint32_t value{};
    for (std::uint32_t shift = 0U; shift < 32U; shift += 8U) {
        value |= static_cast<std::uint32_t>(
                     std::to_integer<std::uint8_t>(
                         input[offset + static_cast<std::size_t>(shift / 8U)]))
                 << shift;
    }
    return value;
}

[[nodiscard]] std::uint64_t get_u64(std::span<const std::byte> input,
                                    std::size_t offset) noexcept {
    std::uint64_t value{};
    for (std::uint32_t shift = 0U; shift < 64U; shift += 8U) {
        value |= static_cast<std::uint64_t>(
                     std::to_integer<std::uint8_t>(
                         input[offset + static_cast<std::size_t>(shift / 8U)]))
                 << shift;
    }
    return value;
}

void put_text(std::vector<std::byte>& output, std::string_view value) {
    for (const char character : value) {
        output.push_back(static_cast<std::byte>(
            static_cast<unsigned char>(character)));
    }
}

void put_bytes(std::vector<std::byte>& output,
               std::span<const std::byte> value) {
    output.insert(output.end(), value.begin(), value.end());
}

[[nodiscard]] std::vector<std::byte> framed(std::vector<std::byte> body) {
    std::vector<std::byte> result;
    result.reserve(prefix_bytes + body.size());
    put_u32(result, static_cast<std::uint32_t>(body.size()));
    put_bytes(result, body);
    return result;
}

[[nodiscard]] bool header_is(std::span<const std::byte> body,
                             std::uint8_t kind) noexcept {
    return body.size() >= 6U &&
        std::equal(protocol_magic.begin(), protocol_magic.end(), body.begin()) &&
        std::to_integer<std::uint8_t>(body[4U]) == protocol_version &&
        std::to_integer<std::uint8_t>(body[5U]) == kind;
}

[[nodiscard]] std::array<std::byte, digest_bytes>
finish_bytes(const core::Sha256Hasher& hash) noexcept {
    const core::Sha256Digest digest = hash.finish();
    std::array<std::byte, digest_bytes> output{};
    std::transform(digest.bytes.begin(), digest.bytes.end(), output.begin(),
                   [](core::u8 value) { return std::byte{value}; });
    return output;
}

[[nodiscard]] std::array<std::byte, digest_bytes>
sha256(std::span<const std::byte> bytes) noexcept {
    core::Sha256Hasher hash;
    hash.update(bytes);
    return finish_bytes(hash);
}

[[nodiscard]] std::array<std::byte, digest_bytes>
hmac(std::string_view secret, std::span<const std::byte> message) noexcept {
    constexpr std::size_t block_size = 64U;
    std::array<std::byte, block_size> key{};
    if (secret.size() > block_size) {
        const auto secret_bytes = std::as_bytes(std::span{secret});
        const auto reduced = sha256(secret_bytes);
        std::copy(reduced.begin(), reduced.end(), key.begin());
    } else {
        for (std::size_t index = 0U; index < secret.size(); ++index) {
            key[index] = static_cast<std::byte>(
                static_cast<unsigned char>(secret[index]));
        }
    }
    std::array<std::byte, block_size> inner_pad{};
    std::array<std::byte, block_size> outer_pad{};
    for (std::size_t index = 0U; index < block_size; ++index) {
        inner_pad[index] = key[index] ^ std::byte{0x36U};
        outer_pad[index] = key[index] ^ std::byte{0x5cU};
    }
    core::Sha256Hasher inner;
    inner.update(std::span<const std::byte>{inner_pad});
    inner.update(message);
    const auto inner_digest = finish_bytes(inner);
    core::Sha256Hasher outer;
    outer.update(std::span<const std::byte>{outer_pad});
    outer.update(std::span<const std::byte>{inner_digest});
    return finish_bytes(outer);
}

[[nodiscard]] bool constant_time_equal(std::span<const std::byte> left,
                                       std::span<const std::byte> right) noexcept {
    if (left.size() != right.size()) {
        return false;
    }
    std::uint8_t difference{};
    for (std::size_t index = 0U; index < left.size(); ++index) {
        difference |= std::to_integer<std::uint8_t>(left[index] ^ right[index]);
    }
    return difference == 0U;
}

[[nodiscard]] std::vector<std::byte> request_mac_input(
    core::u32 node_index, ClusterLifecycleCommand command,
    core::u64 request_id,
    std::span<const std::byte, nonce_bytes> nonce) {
    std::vector<std::byte> input;
    input.reserve(request_domain.size() + 1U + 4U + 8U + nonce.size());
    put_text(input, request_domain);
    input.push_back(static_cast<std::byte>(command));
    put_u32(input, node_index);
    put_u64(input, request_id);
    put_bytes(input, nonce);
    return input;
}

[[nodiscard]] std::vector<std::byte> response_mac_input(
    std::span<const std::byte> response_without_tag,
    std::span<const std::byte, nonce_bytes> nonce) {
    std::vector<std::byte> input;
    input.reserve(response_domain.size() + nonce.size() +
                  response_without_tag.size());
    put_text(input, response_domain);
    put_bytes(input, nonce);
    put_bytes(input, response_without_tag);
    return input;
}

[[nodiscard]] std::vector<std::byte> machine_info_request_mac_input(
    core::u32 node_index, core::u64 request_id,
    std::span<const std::byte, nonce_bytes> nonce) {
    std::vector<std::byte> input;
    input.reserve(machine_info_request_domain.size() + 4U + 8U +
                  nonce.size());
    put_text(input, machine_info_request_domain);
    put_u32(input, node_index);
    put_u64(input, request_id);
    put_bytes(input, nonce);
    return input;
}

[[nodiscard]] std::vector<std::byte> machine_info_response_mac_input(
    std::span<const std::byte> response_without_tag,
    std::span<const std::byte, nonce_bytes> nonce) {
    std::vector<std::byte> input;
    input.reserve(machine_info_response_domain.size() + nonce.size() +
                  response_without_tag.size());
    put_text(input, machine_info_response_domain);
    put_bytes(input, nonce);
    put_bytes(input, response_without_tag);
    return input;
}

[[nodiscard]] std::vector<std::byte> asset_readiness_request_mac_input(
    std::span<const std::byte> request_without_tag,
    std::span<const std::byte, nonce_bytes> nonce) {
    std::vector<std::byte> input;
    input.reserve(asset_readiness_request_domain.size() + nonce.size() +
                  request_without_tag.size());
    put_text(input, asset_readiness_request_domain);
    put_bytes(input, nonce);
    put_bytes(input, request_without_tag);
    return input;
}

[[nodiscard]] std::vector<std::byte> asset_readiness_response_mac_input(
    std::span<const std::byte> response_without_tag,
    std::span<const std::byte, nonce_bytes> nonce) {
    std::vector<std::byte> input;
    input.reserve(asset_readiness_response_domain.size() + nonce.size() +
                  response_without_tag.size());
    put_text(input, asset_readiness_response_domain);
    put_bytes(input, nonce);
    put_bytes(input, response_without_tag);
    return input;
}

[[nodiscard]] std::vector<std::byte> sync_status_request_mac_input(
    core::u32 node_index, core::u64 request_id,
    std::span<const std::byte, nonce_bytes> nonce) {
    std::vector<std::byte> input;
    input.reserve(sync_status_request_domain.size() + 4U + 8U + nonce.size());
    put_text(input, sync_status_request_domain);
    put_u32(input, node_index);
    put_u64(input, request_id);
    put_bytes(input, nonce);
    return input;
}

[[nodiscard]] std::vector<std::byte> sync_status_response_mac_input(
    std::span<const std::byte> response_without_tag,
    std::span<const std::byte, nonce_bytes> nonce) {
    std::vector<std::byte> input;
    input.reserve(sync_status_response_domain.size() + nonce.size() +
                  response_without_tag.size());
    put_text(input, sync_status_response_domain);
    put_bytes(input, nonce);
    put_bytes(input, response_without_tag);
    return input;
}

[[nodiscard]] std::vector<std::byte> node_log_request_mac_input(
    core::u32 node_index, std::uint16_t max_lines, core::u64 request_id,
    std::span<const std::byte, nonce_bytes> nonce) {
    std::vector<std::byte> input;
    input.reserve(node_log_request_domain.size() + 2U + 4U + 8U +
                  nonce.size());
    put_text(input, node_log_request_domain);
    put_u16(input, max_lines);
    put_u32(input, node_index);
    put_u64(input, request_id);
    put_bytes(input, nonce);
    return input;
}

[[nodiscard]] std::vector<std::byte> node_log_response_mac_input(
    std::span<const std::byte> response_without_tag,
    std::span<const std::byte, nonce_bytes> nonce) {
    std::vector<std::byte> input;
    input.reserve(node_log_response_domain.size() + nonce.size() +
                  response_without_tag.size());
    put_text(input, node_log_response_domain);
    put_bytes(input, nonce);
    put_bytes(input, response_without_tag);
    return input;
}

void put_asset_source(std::vector<std::byte>& output,
                      std::string_view source) {
    put_u16(output, static_cast<std::uint16_t>(source.size()));
    put_text(output, source);
}

void put_asset_requirement(std::vector<std::byte>& output,
                           const ClusterAssetRequirement& requirement) {
    put_asset_source(output, requirement.source);
    output.push_back(requirement.fingerprinted ? std::byte{1U}
                                               : std::byte{0U});
    if (!requirement.fingerprinted) {
        return;
    }
    put_u64(output, requirement.expected_byte_length);
    for (const core::u8 byte : requirement.expected_sha256) {
        output.push_back(static_cast<std::byte>(byte));
    }
}

// Reads one length-prefixed source without ever passing `limit`, which the
// callers set to the start of the authentication tag. A truncated or
// over-long entry is a protocol error rather than a short read.
[[nodiscard]] bool get_asset_source(std::span<const std::byte> input,
                                    std::size_t limit, std::size_t& cursor,
                                    std::string& source) {
    if (limit > input.size() || cursor > limit || limit - cursor < 2U) {
        return false;
    }
    const std::size_t length = get_u16(input, cursor);
    cursor += 2U;
    if (length == 0U || length > max_cluster_asset_source_bytes ||
        limit - cursor < length) {
        return false;
    }
    source.resize(length);
    for (std::size_t index = 0U; index < length; ++index) {
        source[index] = static_cast<char>(
            std::to_integer<unsigned char>(input[cursor + index]));
    }
    cursor += length;
    return true;
}

[[nodiscard]] bool get_asset_requirement(
    std::span<const std::byte> input, std::size_t limit,
    std::size_t& cursor, ClusterAssetRequirement& requirement) {
    if (!get_asset_source(input, limit, cursor, requirement.source) ||
        cursor >= limit) {
        return false;
    }
    const core::u8 fingerprinted =
        std::to_integer<core::u8>(input[cursor++]);
    if (fingerprinted > 1U) {
        return false;
    }
    requirement.fingerprinted = fingerprinted == 1U;
    requirement.expected_byte_length = 0U;
    requirement.expected_sha256.fill(0U);
    if (!requirement.fingerprinted) {
        return true;
    }
    constexpr std::size_t fingerprint_bytes = 8U + 32U;
    if (limit - cursor < fingerprint_bytes) {
        return false;
    }
    requirement.expected_byte_length = get_u64(input, cursor);
    cursor += 8U;
    for (core::u8& byte : requirement.expected_sha256) {
        byte = std::to_integer<core::u8>(input[cursor++]);
    }
    return true;
}

[[nodiscard]] bool valid_asset_requirements(
    std::span<const ClusterAssetRequirement> requirements) noexcept {
    if (requirements.size() > max_cluster_asset_readiness_entries) {
        return false;
    }
    for (std::size_t index = 0U; index < requirements.size(); ++index) {
        const auto& requirement = requirements[index];
        if (requirement.source.empty() ||
            requirement.source.size() > max_cluster_asset_source_bytes) {
            return false;
        }
        if (!requirement.fingerprinted &&
            (requirement.expected_byte_length != 0U ||
             std::any_of(requirement.expected_sha256.begin(),
                         requirement.expected_sha256.end(),
                         [](core::u8 byte) { return byte != 0U; }))) {
            return false;
        }
        for (std::size_t earlier = 0U; earlier < index; ++earlier) {
            if (requirements[earlier].source == requirement.source) {
                return false;
            }
        }
    }
    return true;
}

[[nodiscard]] std::vector<std::byte> challenge_packet(
    std::span<const std::byte, nonce_bytes> nonce) {
    std::vector<std::byte> body;
    body.reserve(40U);
    put_bytes(body, protocol_magic);
    body.push_back(static_cast<std::byte>(protocol_version));
    body.push_back(static_cast<std::byte>(challenge_kind));
    put_u16(body, 0U);
    put_bytes(body, nonce);
    return framed(std::move(body));
}

[[nodiscard]] bool parse_challenge(
    std::span<const std::byte> packet,
    std::array<std::byte, nonce_bytes>& nonce) noexcept {
    if (packet.size() != prefix_bytes + 40U) {
        return false;
    }
    const auto body = packet.subspan(prefix_bytes);
    if (!header_is(body, challenge_kind) || get_u16(body, 6U) != 0U) {
        return false;
    }
    std::copy(body.begin() + 8, body.end(), nonce.begin());
    return true;
}

[[nodiscard]] std::vector<std::byte> request_packet(
    std::string_view secret, core::u32 node_index,
    ClusterLifecycleCommand command, core::u64 request_id,
    std::span<const std::byte, nonce_bytes> nonce) {
    std::vector<std::byte> body;
    body.reserve(84U);
    put_bytes(body, protocol_magic);
    body.push_back(static_cast<std::byte>(protocol_version));
    body.push_back(static_cast<std::byte>(request_kind));
    body.push_back(static_cast<std::byte>(command));
    body.push_back(std::byte{});
    put_u32(body, node_index);
    put_u64(body, request_id);
    put_bytes(body, nonce);
    const auto mac_input = request_mac_input(node_index, command, request_id,
                                             nonce);
    const auto tag = hmac(secret, mac_input);
    put_bytes(body, tag);
    return framed(std::move(body));
}

struct ParsedRequest final {
    core::u32 node_index{};
    ClusterLifecycleCommand command{ClusterLifecycleCommand::Status};
    core::u64 request_id{};
    std::array<std::byte, digest_bytes> tag{};
};

[[nodiscard]] bool parse_request(
    std::span<const std::byte> packet,
    std::span<const std::byte, nonce_bytes> expected_nonce,
    ParsedRequest& output) noexcept {
    if (packet.size() != prefix_bytes + 84U) {
        return false;
    }
    const auto body = packet.subspan(prefix_bytes);
    if (!header_is(body, request_kind) || body[7U] != std::byte{}) {
        return false;
    }
    const auto command = std::to_integer<std::uint8_t>(body[6U]);
    if (command > static_cast<std::uint8_t>(ClusterLifecycleCommand::Stop)) {
        return false;
    }
    const auto nonce = body.subspan(20U, nonce_bytes);
    if (!constant_time_equal(nonce, expected_nonce)) {
        return false;
    }
    output.node_index = get_u32(body, 8U);
    output.command = static_cast<ClusterLifecycleCommand>(command);
    output.request_id = get_u64(body, 12U);
    std::copy(body.begin() + 52, body.end(), output.tag.begin());
    return true;
}

[[nodiscard]] std::vector<std::byte> machine_info_request_packet(
    std::string_view secret, core::u32 node_index, core::u64 request_id,
    std::span<const std::byte, nonce_bytes> nonce) {
    std::vector<std::byte> body;
    body.reserve(84U);
    put_bytes(body, protocol_magic);
    body.push_back(static_cast<std::byte>(protocol_version));
    body.push_back(static_cast<std::byte>(machine_info_request_kind));
    put_u16(body, 0U);
    put_u32(body, node_index);
    put_u64(body, request_id);
    put_bytes(body, nonce);
    const auto mac_input =
        machine_info_request_mac_input(node_index, request_id, nonce);
    put_bytes(body, hmac(secret, mac_input));
    return framed(std::move(body));
}

struct ParsedMachineInfoRequest final {
    core::u32 node_index{};
    core::u64 request_id{};
    std::array<std::byte, digest_bytes> tag{};
};

[[nodiscard]] bool parse_machine_info_request(
    std::span<const std::byte> packet,
    std::span<const std::byte, nonce_bytes> expected_nonce,
    ParsedMachineInfoRequest& output) noexcept {
    if (packet.size() != prefix_bytes + 84U) {
        return false;
    }
    const auto body = packet.subspan(prefix_bytes);
    if (!header_is(body, machine_info_request_kind) ||
        get_u16(body, 6U) != 0U) {
        return false;
    }
    const auto nonce = body.subspan(20U, nonce_bytes);
    if (!constant_time_equal(nonce, expected_nonce)) {
        return false;
    }
    output.node_index = get_u32(body, 8U);
    output.request_id = get_u64(body, 12U);
    std::copy(body.begin() + 52, body.end(), output.tag.begin());
    return true;
}

[[nodiscard]] std::vector<std::byte> asset_readiness_request_packet(
    std::string_view secret, core::u32 node_index, core::u64 request_id,
    std::span<const ClusterAssetRequirement> requirements,
    std::span<const std::byte, nonce_bytes> nonce) {
    std::vector<std::byte> body;
    body.reserve(84U + requirements.size() * 104U);
    put_bytes(body, protocol_magic);
    body.push_back(static_cast<std::byte>(protocol_version));
    body.push_back(static_cast<std::byte>(asset_readiness_request_kind));
    put_u16(body, static_cast<std::uint16_t>(requirements.size()));
    put_u32(body, node_index);
    put_u64(body, request_id);
    put_bytes(body, nonce);
    for (const ClusterAssetRequirement& requirement : requirements) {
        put_asset_requirement(body, requirement);
    }
    const auto mac_input = asset_readiness_request_mac_input(body, nonce);
    put_bytes(body, hmac(secret, mac_input));
    return framed(std::move(body));
}

struct ParsedAssetReadinessRequest final {
    core::u32 node_index{};
    core::u64 request_id{};
    std::vector<ClusterAssetRequirement> requirements;
    std::array<std::byte, digest_bytes> tag{};
};

[[nodiscard]] bool parse_asset_readiness_request(
    std::span<const std::byte> packet,
    std::span<const std::byte, nonce_bytes> expected_nonce,
    ParsedAssetReadinessRequest& output) {
    constexpr std::size_t fixed_body_bytes = 84U;
    if (packet.size() < prefix_bytes + fixed_body_bytes ||
        packet.size() > max_cluster_asset_readiness_message_bytes) {
        return false;
    }
    const auto body = packet.subspan(prefix_bytes);
    if (!header_is(body, asset_readiness_request_kind)) {
        return false;
    }
    const std::size_t count = get_u16(body, 6U);
    if (count > max_cluster_asset_readiness_entries) {
        return false;
    }
    const auto nonce = body.subspan(20U, nonce_bytes);
    if (!constant_time_equal(nonce, expected_nonce)) {
        return false;
    }
    output.node_index = get_u32(body, 8U);
    output.request_id = get_u64(body, 12U);
    output.requirements.clear();
    output.requirements.reserve(count);
    const std::size_t tag_offset = body.size() - digest_bytes;
    std::size_t cursor = 52U;
    for (std::size_t index = 0U; index < count; ++index) {
        ClusterAssetRequirement requirement{};
        if (!get_asset_requirement(body, tag_offset, cursor, requirement)) {
            return false;
        }
        output.requirements.push_back(std::move(requirement));
    }
    if (cursor != tag_offset ||
        !valid_asset_requirements(output.requirements)) {
        return false;
    }
    std::copy(body.begin() + static_cast<std::ptrdiff_t>(cursor), body.end(),
              output.tag.begin());
    return true;
}

[[nodiscard]] std::vector<std::byte> response_packet(
    std::string_view secret, ClusterLifecycleReply reply,
    core::u64 request_id,
    std::span<const std::byte, nonce_bytes> nonce) {
    if (reply.message.size() > max_status_text_bytes) {
        reply.message.resize(max_status_text_bytes);
    }
    std::vector<std::byte> body;
    body.reserve(62U + reply.message.size());
    put_bytes(body, protocol_magic);
    body.push_back(static_cast<std::byte>(protocol_version));
    body.push_back(static_cast<std::byte>(response_kind));
    body.push_back(static_cast<std::byte>(reply.outcome));
    body.push_back(static_cast<std::byte>(reply.state));
    put_u32(body, reply.node_index);
    put_u64(body, reply.generation);
    put_u64(body, request_id);
    put_u16(body, static_cast<std::uint16_t>(reply.message.size()));
    put_text(body, reply.message);
    const auto mac_input = response_mac_input(body, nonce);
    const auto tag = hmac(secret, mac_input);
    put_bytes(body, tag);
    return framed(std::move(body));
}

enum class ResponseParse : std::uint8_t {
    Ok,
    Protocol,
    Authentication,
};

[[nodiscard]] ResponseParse parse_response(
    std::span<const std::byte> packet, std::string_view secret,
    core::u64 expected_request_id,
    std::span<const std::byte, nonce_bytes> nonce,
    ClusterLifecycleReply& output) {
    if (packet.size() < prefix_bytes + 62U ||
        packet.size() > max_lifecycle_message_bytes) {
        return ResponseParse::Protocol;
    }
    const auto body = packet.subspan(prefix_bytes);
    if (!header_is(body, response_kind)) {
        return ResponseParse::Protocol;
    }
    const auto outcome = std::to_integer<std::uint8_t>(body[6U]);
    const auto state = std::to_integer<std::uint8_t>(body[7U]);
    if (outcome > static_cast<std::uint8_t>(ClusterLifecycleOutcome::Busy) ||
        state > static_cast<std::uint8_t>(ClusterProcessState::Faulted) ||
        get_u64(body, 20U) != expected_request_id) {
        return ResponseParse::Protocol;
    }
    const std::size_t message_size = get_u16(body, 28U);
    if (message_size > max_status_text_bytes ||
        body.size() != 30U + message_size + digest_bytes) {
        return ResponseParse::Protocol;
    }
    const auto without_tag = body.first(body.size() - digest_bytes);
    const auto received_tag = body.last(digest_bytes);
    const auto mac_input = response_mac_input(without_tag, nonce);
    const auto expected_tag = hmac(secret, mac_input);
    if (!constant_time_equal(received_tag, expected_tag)) {
        return ResponseParse::Authentication;
    }
    output.outcome = static_cast<ClusterLifecycleOutcome>(outcome);
    output.state = static_cast<ClusterProcessState>(state);
    output.node_index = get_u32(body, 8U);
    output.generation = get_u64(body, 12U);
    output.message.assign(
        reinterpret_cast<const char*>(body.data() + 30U), message_size);
    return ResponseParse::Ok;
}

[[nodiscard]] std::vector<std::byte> asset_readiness_response_packet(
    std::string_view secret, ClusterAssetReadinessReply reply,
    core::u64 request_id,
    std::span<const std::byte, nonce_bytes> nonce) {
    bool valid_entries =
        reply.entries.size() <= max_cluster_asset_readiness_entries;
    for (std::size_t index = 0U;
         valid_entries && index < reply.entries.size(); ++index) {
        const auto& entry = reply.entries[index];
            valid_entries = !entry.source.empty() &&
            entry.source.size() <= max_cluster_asset_source_bytes &&
            static_cast<core::u8>(entry.state) <= static_cast<core::u8>(
                ClusterAssetReadinessState::VerificationFailed);
        for (std::size_t earlier = 0U;
             valid_entries && earlier < index; ++earlier) {
            valid_entries = reply.entries[earlier].source != entry.source;
        }
    }
    if (static_cast<core::u8>(reply.availability) >
        static_cast<core::u8>(ClusterAssetReadinessAvailability::
                                  ConfigurationMismatch)) {
        reply.availability = ClusterAssetReadinessAvailability::Failed;
    }
    if (reply.availability != ClusterAssetReadinessAvailability::Available ||
        !valid_entries) {
        if (!valid_entries) {
            reply.availability = ClusterAssetReadinessAvailability::Failed;
        }
        reply.entries.clear();
    }
    reply.ready = 0U;
    reply.missing = 0U;
    reply.mismatched = 0U;
    reply.verification_failed = 0U;
    if (reply.availability == ClusterAssetReadinessAvailability::Available) {
        for (const ClusterAssetReadinessEntry& entry : reply.entries) {
            switch (entry.state) {
            case ClusterAssetReadinessState::Ready:
                ++reply.ready;
                break;
            case ClusterAssetReadinessState::Missing:
                ++reply.missing;
                break;
            case ClusterAssetReadinessState::ByteLengthMismatch:
            case ClusterAssetReadinessState::Sha256Mismatch:
                ++reply.mismatched;
                break;
            case ClusterAssetReadinessState::VerificationFailed:
                ++reply.verification_failed;
                break;
            }
        }
    }

    std::vector<std::byte> body;
    body.reserve(62U + reply.entries.size() * 64U);
    put_bytes(body, protocol_magic);
    body.push_back(static_cast<std::byte>(protocol_version));
    body.push_back(static_cast<std::byte>(asset_readiness_response_kind));
    body.push_back(static_cast<std::byte>(reply.availability));
    body.push_back(std::byte{});
    put_u32(body, reply.node_index);
    put_u16(body, static_cast<std::uint16_t>(reply.entries.size()));
    put_u16(body, static_cast<std::uint16_t>(reply.ready));
    put_u16(body, static_cast<std::uint16_t>(reply.missing));
    put_u16(body, static_cast<std::uint16_t>(reply.mismatched));
    put_u16(body, static_cast<std::uint16_t>(reply.verification_failed));
    put_u64(body, request_id);
    for (const ClusterAssetReadinessEntry& entry : reply.entries) {
        put_asset_source(body, entry.source);
        body.push_back(static_cast<std::byte>(entry.state));
    }
    const auto mac_input = asset_readiness_response_mac_input(body, nonce);
    put_bytes(body, hmac(secret, mac_input));
    return framed(std::move(body));
}

[[nodiscard]] ResponseParse parse_asset_readiness_response(
    std::span<const std::byte> packet, std::string_view secret,
    core::u64 expected_request_id,
    std::span<const ClusterAssetRequirement> expected_requirements,
    std::span<const std::byte, nonce_bytes> nonce,
    ClusterAssetReadinessReply& output) {
    constexpr std::size_t fixed_body_bytes = 62U;
    if (packet.size() < prefix_bytes + fixed_body_bytes ||
        packet.size() > max_cluster_asset_readiness_message_bytes) {
        return ResponseParse::Protocol;
    }
    const auto body = packet.subspan(prefix_bytes);
    if (!header_is(body, asset_readiness_response_kind) ||
        body[7U] != std::byte{} ||
        get_u64(body, 22U) != expected_request_id) {
        return ResponseParse::Protocol;
    }
    const auto availability = std::to_integer<core::u8>(body[6U]);
    const std::size_t count = get_u16(body, 12U);
    const core::u32 ready = get_u16(body, 14U);
    const core::u32 missing = get_u16(body, 16U);
    const core::u32 mismatched = get_u16(body, 18U);
    const core::u32 verification_failed = get_u16(body, 20U);
    if (availability > static_cast<core::u8>(
                           ClusterAssetReadinessAvailability::
                               ConfigurationMismatch) ||
        count > max_cluster_asset_readiness_entries) {
        return ResponseParse::Protocol;
    }
    const std::size_t tag_offset = body.size() - digest_bytes;
    const auto without_tag = body.first(tag_offset);
    const auto received_tag = body.last(digest_bytes);
    const auto expected_tag = hmac(
        secret, asset_readiness_response_mac_input(without_tag, nonce));
    if (!constant_time_equal(received_tag, expected_tag)) {
        return ResponseParse::Authentication;
    }

    const auto decoded_availability =
        static_cast<ClusterAssetReadinessAvailability>(availability);
    if (decoded_availability != ClusterAssetReadinessAvailability::Available) {
        if (count != 0U || ready != 0U || missing != 0U ||
            mismatched != 0U || verification_failed != 0U ||
            tag_offset != 30U) {
            return ResponseParse::Protocol;
        }
        output = ClusterAssetReadinessReply{};
        output.availability = decoded_availability;
        output.node_index = get_u32(body, 8U);
        return ResponseParse::Ok;
    }
    if (count != expected_requirements.size() ||
        ready + missing + mismatched + verification_failed != count) {
        return ResponseParse::Protocol;
    }

    ClusterAssetReadinessReply decoded{};
    decoded.availability = decoded_availability;
    decoded.node_index = get_u32(body, 8U);
    decoded.ready = ready;
    decoded.missing = missing;
    decoded.mismatched = mismatched;
    decoded.verification_failed = verification_failed;
    decoded.entries.reserve(count);
    core::u32 counted_ready{};
    core::u32 counted_missing{};
    core::u32 counted_mismatched{};
    core::u32 counted_verification_failed{};
    std::size_t cursor = 30U;
    for (std::size_t index = 0U; index < count; ++index) {
        std::string source;
        if (!get_asset_source(body, tag_offset, cursor, source) ||
            source != expected_requirements[index].source ||
            tag_offset - cursor < 1U) {
            return ResponseParse::Protocol;
        }
        const auto state = std::to_integer<core::u8>(body[cursor]);
        ++cursor;
        if (state > static_cast<core::u8>(
                        ClusterAssetReadinessState::VerificationFailed)) {
            return ResponseParse::Protocol;
        }
        const auto decoded_state =
            static_cast<ClusterAssetReadinessState>(state);
        switch (decoded_state) {
        case ClusterAssetReadinessState::Ready:
            ++counted_ready;
            break;
        case ClusterAssetReadinessState::Missing:
            ++counted_missing;
            break;
        case ClusterAssetReadinessState::ByteLengthMismatch:
        case ClusterAssetReadinessState::Sha256Mismatch:
            ++counted_mismatched;
            break;
        case ClusterAssetReadinessState::VerificationFailed:
            ++counted_verification_failed;
            break;
        }
        decoded.entries.push_back(
            ClusterAssetReadinessEntry{std::move(source), decoded_state});
    }
    if (cursor != tag_offset || counted_ready != ready ||
        counted_missing != missing || counted_mismatched != mismatched ||
        counted_verification_failed != verification_failed) {
        return ResponseParse::Protocol;
    }
    output = std::move(decoded);
    return ResponseParse::Ok;
}

[[nodiscard]] ClusterMachineInfo failed_machine_info(core::u32 node_index,
                                                      std::string message) {
    ClusterMachineInfo result{};
    result.availability = ClusterMachineInfoAvailability::Failed;
    result.display_state = ClusterDisplayEnumerationState::Failed;
    result.node_index = node_index;
    result.message = std::move(message);
    return result;
}

[[nodiscard]] ClusterMachineInfo unavailable_machine_info(
    core::u32 node_index) {
    ClusterMachineInfo result{};
    result.availability = ClusterMachineInfoAvailability::Unavailable;
    result.display_state = ClusterDisplayEnumerationState::Unsupported;
    result.node_index = node_index;
    result.message = "machine inventory unavailable";
    return result;
}

[[nodiscard]] ClusterMachineInfo mismatch_machine_info(core::u32 node_index) {
    ClusterMachineInfo result{};
    result.availability =
        ClusterMachineInfoAvailability::ConfigurationMismatch;
    result.display_state = ClusterDisplayEnumerationState::Unsupported;
    result.node_index = node_index;
    result.message = "listener owns a different node index";
    return result;
}

[[nodiscard]] bool normalize_machine_info(ClusterMachineInfo& info,
                                          core::u32 node_index) {
    info.node_index = node_index;
    if (static_cast<std::uint8_t>(info.availability) >
            static_cast<std::uint8_t>(ClusterMachineInfoAvailability::Failed) ||
        static_cast<std::uint8_t>(info.display_state) >
            static_cast<std::uint8_t>(ClusterDisplayEnumerationState::Failed) ||
        (info.physical_memory_bytes != 0U &&
         info.available_memory_bytes > info.physical_memory_bytes)) {
        info = failed_machine_info(node_index,
                                   "invalid machine inventory state");
        return true;
    }
    bool valid = valid_operator_text(info.host_name) &&
                 valid_operator_text(info.operating_system) &&
                 valid_operator_text(info.message);
    for (const ClusterGpuAdapterInfo& adapter : info.adapters) {
        valid = valid && valid_operator_text(adapter.name);
    }
    for (const ClusterDisplayTargetInfo& target : info.display_targets) {
        valid = valid && valid_operator_text(target.name) &&
                static_cast<std::uint8_t>(target.technology) <=
                    static_cast<std::uint8_t>(
                        ClusterVideoOutputTechnology::Other) &&
                ((target.width == 0U) == (target.height == 0U)) &&
                ((target.refresh_numerator == 0U) ==
                 (target.refresh_denominator == 0U));
        for (const ClusterMosaicTile& tile : target.mosaic_tiles) {
            valid = valid && tile.width != 0U && tile.height != 0U;
        }
    }
    if (!valid) {
        info = failed_machine_info(
            node_index, "machine inventory contained invalid text");
        return true;
    }

    if (info.adapters.size() > max_cluster_machine_gpu_adapters) {
        info.adapters.resize(max_cluster_machine_gpu_adapters);
        info.truncated = true;
    }
    if (info.display_targets.size() >
        max_cluster_machine_display_targets) {
        info.display_targets.resize(max_cluster_machine_display_targets);
        info.truncated = true;
    }
    truncate_utf8(info.host_name, max_cluster_machine_host_name_bytes,
                  info.truncated);
    truncate_utf8(info.operating_system,
                  max_cluster_machine_operating_system_bytes,
                  info.truncated);
    truncate_utf8(info.message, max_cluster_machine_message_bytes,
                  info.truncated);
    for (ClusterGpuAdapterInfo& adapter : info.adapters) {
        truncate_utf8(adapter.name, max_cluster_machine_adapter_name_bytes,
                      info.truncated);
    }
    for (ClusterDisplayTargetInfo& target : info.display_targets) {
        truncate_utf8(target.name, max_cluster_machine_display_name_bytes,
                      info.truncated);
        if (target.mosaic_tiles.size() > max_cluster_display_mosaic_tiles) {
            // Half a grid would misplace every cable; report none.
            target.mosaic_tiles.clear();
            info.truncated = true;
        }
    }
    return true;
}

[[nodiscard]] std::vector<std::byte> machine_info_response_packet(
    std::string_view secret, ClusterMachineInfo info, core::u64 request_id,
    std::span<const std::byte, nonce_bytes> nonce) {
    std::vector<std::byte> body;
    body.reserve(max_cluster_machine_info_message_bytes);
    put_bytes(body, protocol_magic);
    body.push_back(static_cast<std::byte>(protocol_version));
    body.push_back(static_cast<std::byte>(machine_info_response_kind));
    body.push_back(static_cast<std::byte>(info.availability));
    body.push_back(static_cast<std::byte>(info.display_state));
    put_u32(body, info.node_index);
    put_u64(body, info.sample_generation);
    put_u64(body, request_id);
    put_u16(body, info.truncated ? 1U : 0U);
    put_u32(body, info.logical_cpu_count);
    put_u64(body, info.uptime_ms);
    put_u64(body, info.physical_memory_bytes);
    put_u64(body, info.available_memory_bytes);
    body.push_back(static_cast<std::byte>(info.adapters.size()));
    body.push_back(static_cast<std::byte>(info.display_targets.size()));
    body.push_back(static_cast<std::byte>(info.host_name.size()));
    body.push_back(static_cast<std::byte>(info.operating_system.size()));
    body.push_back(static_cast<std::byte>(info.message.size()));
    body.push_back(std::byte{});
    put_text(body, info.host_name);
    put_text(body, info.operating_system);
    put_text(body, info.message);

    for (const ClusterGpuAdapterInfo& adapter : info.adapters) {
        put_u64(body, adapter.adapter_id);
        put_u32(body, adapter.vendor_id);
        put_u32(body, adapter.device_id);
        put_u32(body, adapter.subsystem_id);
        put_u32(body, adapter.revision);
        put_u64(body, adapter.dedicated_video_memory_bytes);
        put_u64(body, adapter.shared_system_memory_bytes);
        const std::uint8_t flags =
            static_cast<std::uint8_t>((adapter.software ? 1U : 0U) |
                                      (adapter.remote ? 2U : 0U));
        body.push_back(static_cast<std::byte>(flags));
        body.push_back(static_cast<std::byte>(adapter.name.size()));
        put_u16(body, 0U);
        put_text(body, adapter.name);
    }
    for (const ClusterDisplayTargetInfo& target : info.display_targets) {
        put_u64(body, target.adapter_id);
        put_u32(body, target.target_id);
        put_u32(body, target.connector_instance);
        put_u16(body, target.edid_manufacturer_id);
        put_u16(body, target.edid_product_code_id);
        body.push_back(static_cast<std::byte>(target.technology));
        const std::uint8_t flags =
            static_cast<std::uint8_t>((target.active ? 1U : 0U) |
                                      (target.available ? 2U : 0U));
        body.push_back(static_cast<std::byte>(flags));
        put_u16(body, 0U);
        put_u32(body, target.width);
        put_u32(body, target.height);
        put_u32(body, target.refresh_numerator);
        put_u32(body, target.refresh_denominator);
        body.push_back(static_cast<std::byte>(target.name.size()));
        body.push_back(static_cast<std::byte>(target.mosaic_tiles.size()));
        body.push_back(std::byte{});
        body.push_back(std::byte{});
        put_text(body, target.name);
        for (const ClusterMosaicTile& tile : target.mosaic_tiles) {
            put_u32(body, tile.x);
            put_u32(body, tile.y);
            put_u32(body, tile.width);
            put_u32(body, tile.height);
        }
    }
    const auto mac_input = machine_info_response_mac_input(body, nonce);
    put_bytes(body, hmac(secret, mac_input));
    return framed(std::move(body));
}

[[nodiscard]] bool parse_bounded_text(std::span<const std::byte> body,
                                      std::size_t tag_offset,
                                      std::size_t& cursor,
                                      std::size_t length,
                                      std::size_t maximum,
                                      std::string& output) {
    if (length > maximum || cursor > tag_offset ||
        length > tag_offset - cursor) {
        return false;
    }
    const std::string_view value{
        reinterpret_cast<const char*>(body.data() + cursor), length};
    if (!valid_operator_text(value)) {
        return false;
    }
    output.assign(value);
    cursor += length;
    return true;
}

[[nodiscard]] ResponseParse parse_machine_info_response(
    std::span<const std::byte> packet, std::string_view secret,
    core::u64 expected_request_id,
    std::span<const std::byte, nonce_bytes> nonce,
    ClusterMachineInfo& output) {
    constexpr std::size_t fixed_body_bytes = 64U;
    if (packet.size() < prefix_bytes + fixed_body_bytes + digest_bytes ||
        packet.size() > max_cluster_machine_info_message_bytes) {
        return ResponseParse::Protocol;
    }
    const auto body = packet.subspan(prefix_bytes);
    if (!header_is(body, machine_info_response_kind) ||
        get_u64(body, 20U) != expected_request_id || body[63U] != std::byte{}) {
        return ResponseParse::Protocol;
    }
    const auto availability = std::to_integer<std::uint8_t>(body[6U]);
    const auto display_state = std::to_integer<std::uint8_t>(body[7U]);
    const auto flags = get_u16(body, 28U);
    const std::size_t adapter_count =
        std::to_integer<std::uint8_t>(body[58U]);
    const std::size_t target_count =
        std::to_integer<std::uint8_t>(body[59U]);
    if (availability > static_cast<std::uint8_t>(
                           ClusterMachineInfoAvailability::ConfigurationMismatch) ||
        display_state > static_cast<std::uint8_t>(
                            ClusterDisplayEnumerationState::Failed) ||
        (flags & ~1U) != 0U ||
        adapter_count > max_cluster_machine_gpu_adapters ||
        target_count > max_cluster_machine_display_targets) {
        return ResponseParse::Protocol;
    }
    const std::size_t tag_offset = body.size() - digest_bytes;
    const auto without_tag = body.first(tag_offset);
    const auto received_tag = body.last(digest_bytes);
    const auto expected_tag =
        hmac(secret, machine_info_response_mac_input(without_tag, nonce));
    if (!constant_time_equal(received_tag, expected_tag)) {
        return ResponseParse::Authentication;
    }

    ClusterMachineInfo decoded{};
    decoded.availability =
        static_cast<ClusterMachineInfoAvailability>(availability);
    decoded.display_state =
        static_cast<ClusterDisplayEnumerationState>(display_state);
    decoded.node_index = get_u32(body, 8U);
    decoded.sample_generation = get_u64(body, 12U);
    decoded.truncated = (flags & 1U) != 0U;
    decoded.logical_cpu_count = get_u32(body, 30U);
    decoded.uptime_ms = get_u64(body, 34U);
    decoded.physical_memory_bytes = get_u64(body, 42U);
    decoded.available_memory_bytes = get_u64(body, 50U);
    if (decoded.physical_memory_bytes != 0U &&
        decoded.available_memory_bytes > decoded.physical_memory_bytes) {
        return ResponseParse::Protocol;
    }

    std::size_t cursor = fixed_body_bytes;
    if (!parse_bounded_text(body, tag_offset, cursor,
                            std::to_integer<std::uint8_t>(body[60U]),
                            max_cluster_machine_host_name_bytes,
                            decoded.host_name) ||
        !parse_bounded_text(body, tag_offset, cursor,
                            std::to_integer<std::uint8_t>(body[61U]),
                            max_cluster_machine_operating_system_bytes,
                            decoded.operating_system) ||
        !parse_bounded_text(body, tag_offset, cursor,
                            std::to_integer<std::uint8_t>(body[62U]),
                            max_cluster_machine_message_bytes,
                            decoded.message)) {
        return ResponseParse::Protocol;
    }

    decoded.adapters.reserve(adapter_count);
    for (std::size_t index = 0U; index < adapter_count; ++index) {
        constexpr std::size_t fixed_adapter_bytes = 44U;
        if (cursor > tag_offset || fixed_adapter_bytes > tag_offset - cursor) {
            return ResponseParse::Protocol;
        }
        const auto record = body.subspan(cursor, fixed_adapter_bytes);
        const auto record_flags = std::to_integer<std::uint8_t>(record[40U]);
        const std::size_t name_length =
            std::to_integer<std::uint8_t>(record[41U]);
        if ((record_flags & ~3U) != 0U || get_u16(record, 42U) != 0U) {
            return ResponseParse::Protocol;
        }
        ClusterGpuAdapterInfo adapter{};
        adapter.adapter_id = get_u64(record, 0U);
        adapter.vendor_id = get_u32(record, 8U);
        adapter.device_id = get_u32(record, 12U);
        adapter.subsystem_id = get_u32(record, 16U);
        adapter.revision = get_u32(record, 20U);
        adapter.dedicated_video_memory_bytes = get_u64(record, 24U);
        adapter.shared_system_memory_bytes = get_u64(record, 32U);
        adapter.software = (record_flags & 1U) != 0U;
        adapter.remote = (record_flags & 2U) != 0U;
        cursor += fixed_adapter_bytes;
        if (!parse_bounded_text(body, tag_offset, cursor, name_length,
                                max_cluster_machine_adapter_name_bytes,
                                adapter.name)) {
            return ResponseParse::Protocol;
        }
        decoded.adapters.push_back(std::move(adapter));
    }

    decoded.display_targets.reserve(target_count);
    for (std::size_t index = 0U; index < target_count; ++index) {
        constexpr std::size_t fixed_target_bytes = 44U;
        if (cursor > tag_offset || fixed_target_bytes > tag_offset - cursor) {
            return ResponseParse::Protocol;
        }
        const auto record = body.subspan(cursor, fixed_target_bytes);
        const auto technology = std::to_integer<std::uint8_t>(record[20U]);
        const auto record_flags = std::to_integer<std::uint8_t>(record[21U]);
        const std::size_t name_length =
            std::to_integer<std::uint8_t>(record[40U]);
        const std::size_t tile_count =
            std::to_integer<std::uint8_t>(record[41U]);
        if (technology > static_cast<std::uint8_t>(
                             ClusterVideoOutputTechnology::Other) ||
            (record_flags & ~3U) != 0U || get_u16(record, 22U) != 0U ||
            tile_count > max_cluster_display_mosaic_tiles ||
            record[42U] != std::byte{} || record[43U] != std::byte{}) {
            return ResponseParse::Protocol;
        }
        ClusterDisplayTargetInfo target{};
        target.adapter_id = get_u64(record, 0U);
        target.target_id = get_u32(record, 8U);
        target.connector_instance = get_u32(record, 12U);
        target.edid_manufacturer_id = get_u16(record, 16U);
        target.edid_product_code_id = get_u16(record, 18U);
        target.technology =
            static_cast<ClusterVideoOutputTechnology>(technology);
        target.active = (record_flags & 1U) != 0U;
        target.available = (record_flags & 2U) != 0U;
        target.width = get_u32(record, 24U);
        target.height = get_u32(record, 28U);
        target.refresh_numerator = get_u32(record, 32U);
        target.refresh_denominator = get_u32(record, 36U);
        if ((target.width == 0U) != (target.height == 0U) ||
            (target.refresh_numerator == 0U) !=
                (target.refresh_denominator == 0U)) {
            return ResponseParse::Protocol;
        }
        cursor += fixed_target_bytes;
        if (!parse_bounded_text(body, tag_offset, cursor, name_length,
                                max_cluster_machine_display_name_bytes,
                                target.name)) {
            return ResponseParse::Protocol;
        }
        constexpr std::size_t tile_bytes = 16U;
        if (cursor > tag_offset ||
            tile_count * tile_bytes > tag_offset - cursor) {
            return ResponseParse::Protocol;
        }
        target.mosaic_tiles.reserve(tile_count);
        for (std::size_t tile_index = 0U; tile_index < tile_count;
             ++tile_index) {
            const auto tile_record = body.subspan(cursor, tile_bytes);
            const ClusterMosaicTile tile{
                get_u32(tile_record, 0U), get_u32(tile_record, 4U),
                get_u32(tile_record, 8U), get_u32(tile_record, 12U)};
            if (tile.width == 0U || tile.height == 0U) {
                return ResponseParse::Protocol;
            }
            target.mosaic_tiles.push_back(tile);
            cursor += tile_bytes;
        }
        decoded.display_targets.push_back(std::move(target));
    }
    if (cursor != tag_offset) {
        return ResponseParse::Protocol;
    }
    if (decoded.availability ==
        ClusterMachineInfoAvailability::ConfigurationMismatch) {
        const bool disclosed = decoded.logical_cpu_count != 0U ||
                               decoded.sample_generation != 0U ||
                               decoded.uptime_ms != 0U ||
                               decoded.physical_memory_bytes != 0U ||
                               decoded.available_memory_bytes != 0U ||
                               decoded.truncated || !decoded.host_name.empty() ||
                               !decoded.operating_system.empty() ||
                               !decoded.adapters.empty() ||
                               !decoded.display_targets.empty();
        if (disclosed) {
            return ResponseParse::Protocol;
        }
    }
    output = std::move(decoded);
    return ResponseParse::Ok;
}

[[nodiscard]] std::vector<std::byte> sync_status_request_packet(
    std::string_view secret, core::u32 node_index, core::u64 request_id,
    std::span<const std::byte, nonce_bytes> nonce) {
    std::vector<std::byte> body;
    body.reserve(84U);
    put_bytes(body, protocol_magic);
    body.push_back(static_cast<std::byte>(protocol_version));
    body.push_back(static_cast<std::byte>(sync_status_request_kind));
    put_u16(body, 0U);
    put_u32(body, node_index);
    put_u64(body, request_id);
    put_bytes(body, nonce);
    put_bytes(body, hmac(secret, sync_status_request_mac_input(
                                     node_index, request_id, nonce)));
    return framed(std::move(body));
}

struct ParsedSyncStatusRequest final {
    core::u32 node_index{};
    core::u64 request_id{};
    std::array<std::byte, digest_bytes> tag{};
};

[[nodiscard]] bool parse_sync_status_request(
    std::span<const std::byte> packet,
    std::span<const std::byte, nonce_bytes> expected_nonce,
    ParsedSyncStatusRequest& output) noexcept {
    if (packet.size() != prefix_bytes + 84U) {
        return false;
    }
    const auto body = packet.subspan(prefix_bytes);
    if (!header_is(body, sync_status_request_kind) ||
        get_u16(body, 6U) != 0U) {
        return false;
    }
    const auto nonce = body.subspan(20U, nonce_bytes);
    if (!constant_time_equal(nonce, expected_nonce)) {
        return false;
    }
    output.node_index = get_u32(body, 8U);
    output.request_id = get_u64(body, 12U);
    std::copy(body.begin() + 52, body.end(), output.tag.begin());
    return true;
}

[[nodiscard]] ClusterSyncStatus failed_sync_status(core::u32 node_index,
                                                   std::string detail) {
    ClusterSyncStatus status{};
    status.availability = ClusterSyncStatusAvailability::Failed;
    status.board = ClusterSyncDeviceAvailability::Failed;
    status.reference = ClusterSyncReferenceState::Unknown;
    status.node_index = node_index;
    status.detail = std::move(detail);
    return status;
}

[[nodiscard]] ClusterSyncStatus unavailable_sync_status(core::u32 node_index) {
    ClusterSyncStatus status{};
    status.availability = ClusterSyncStatusAvailability::Unavailable;
    status.board = ClusterSyncDeviceAvailability::Unsupported;
    status.reference = ClusterSyncReferenceState::Unsupported;
    status.node_index = node_index;
    status.detail = "no sync provider configured on this machine";
    return status;
}

[[nodiscard]] ClusterSyncStatus mismatch_sync_status(core::u32 node_index) {
    ClusterSyncStatus status{};
    status.availability = ClusterSyncStatusAvailability::ConfigurationMismatch;
    status.board = ClusterSyncDeviceAvailability::Unknown;
    status.reference = ClusterSyncReferenceState::Unknown;
    status.node_index = node_index;
    status.detail = "listener owns a different node index";
    return status;
}

// Clamps every field a provider could get wrong before it reaches the wire.
// An out-of-range enum or invalid text becomes Failed rather than being
// truncated into a state that reads as locked.
void normalize_sync_status(ClusterSyncStatus& status, core::u32 node_index) {
    status.node_index = node_index;
    if (static_cast<std::uint8_t>(status.availability) >
            static_cast<std::uint8_t>(
                ClusterSyncStatusAvailability::ConfigurationMismatch) ||
        static_cast<std::uint8_t>(status.board) >
            static_cast<std::uint8_t>(ClusterSyncDeviceAvailability::Failed) ||
        static_cast<std::uint8_t>(status.reference) >
            static_cast<std::uint8_t>(
                ClusterSyncReferenceState::Unsupported)) {
        status = failed_sync_status(node_index, "invalid sync status state");
        return;
    }
    bool valid = valid_operator_text(status.detail);
    for (const ClusterSyncOutputStatus& output : status.outputs) {
        valid = valid &&
            static_cast<std::uint8_t>(output.lock) <=
                static_cast<std::uint8_t>(ClusterSyncLockState::Unsupported) &&
            ((output.width == 0U) == (output.height == 0U)) &&
            ((output.refresh_numerator == 0U) ==
             (output.refresh_denominator == 0U));
    }
    if (!valid) {
        status = failed_sync_status(node_index,
                                    "sync status contained invalid fields");
        return;
    }
    if (status.availability != ClusterSyncStatusAvailability::Available) {
        status.outputs.clear();
        status.board =
            status.availability == ClusterSyncStatusAvailability::Unavailable
            ? ClusterSyncDeviceAvailability::Unsupported
            : ClusterSyncDeviceAvailability::Unknown;
        status.simulated = false;
        status.sample_generation = 0U;
        status.loss_of_sync_events = 0U;
    }
    if (status.outputs.size() > max_cluster_sync_outputs) {
        status.outputs.resize(max_cluster_sync_outputs);
        status.truncated = true;
    }
    truncate_utf8(status.detail, max_cluster_sync_detail_bytes,
                  status.truncated);
}

constexpr std::size_t sync_status_fixed_body_bytes = 40U;
constexpr std::size_t sync_status_output_bytes = 36U;

[[nodiscard]] std::vector<std::byte> sync_status_response_packet(
    std::string_view secret, ClusterSyncStatus status, core::u64 request_id,
    std::span<const std::byte, nonce_bytes> nonce) {
    normalize_sync_status(status, status.node_index);
    std::vector<std::byte> body;
    body.reserve(sync_status_fixed_body_bytes + status.detail.size() +
                 status.outputs.size() * sync_status_output_bytes +
                 digest_bytes);
    put_bytes(body, protocol_magic);
    body.push_back(static_cast<std::byte>(protocol_version));
    body.push_back(static_cast<std::byte>(sync_status_response_kind));
    body.push_back(static_cast<std::byte>(status.availability));
    body.push_back(static_cast<std::byte>(status.board));
    put_u32(body, status.node_index);
    put_u64(body, status.sample_generation);
    put_u64(body, request_id);
    put_u64(body, status.loss_of_sync_events);
    body.push_back(static_cast<std::byte>(status.reference));
    const std::uint8_t flags =
        static_cast<std::uint8_t>((status.simulated ? 1U : 0U) |
                                  (status.truncated ? 2U : 0U));
    body.push_back(static_cast<std::byte>(flags));
    body.push_back(static_cast<std::byte>(status.outputs.size()));
    body.push_back(static_cast<std::byte>(status.detail.size()));
    put_text(body, status.detail);
    for (const ClusterSyncOutputStatus& output : status.outputs) {
        put_u64(body, output.adapter_id);
        put_u32(body, output.target_id);
        put_u32(body, output.connector_instance);
        put_u32(body, output.width);
        put_u32(body, output.height);
        put_u32(body, output.refresh_numerator);
        put_u32(body, output.refresh_denominator);
        body.push_back(static_cast<std::byte>(output.lock));
        body.push_back(
            static_cast<std::byte>(output.timing_reported ? 1U : 0U));
        put_u16(body, 0U);
    }
    put_bytes(body, hmac(secret, sync_status_response_mac_input(body, nonce)));
    return framed(std::move(body));
}

[[nodiscard]] ResponseParse parse_sync_status_response(
    std::span<const std::byte> packet, std::string_view secret,
    core::u64 expected_request_id,
    std::span<const std::byte, nonce_bytes> nonce,
    ClusterSyncStatus& output) {
    if (packet.size() <
            prefix_bytes + sync_status_fixed_body_bytes + digest_bytes ||
        packet.size() > max_cluster_sync_status_message_bytes) {
        return ResponseParse::Protocol;
    }
    const auto body = packet.subspan(prefix_bytes);
    if (!header_is(body, sync_status_response_kind) ||
        get_u64(body, 20U) != expected_request_id) {
        return ResponseParse::Protocol;
    }
    const auto availability = std::to_integer<std::uint8_t>(body[6U]);
    const auto board = std::to_integer<std::uint8_t>(body[7U]);
    const auto reference = std::to_integer<std::uint8_t>(body[36U]);
    const auto flags = std::to_integer<std::uint8_t>(body[37U]);
    const std::size_t output_count = std::to_integer<std::uint8_t>(body[38U]);
    const std::size_t detail_length = std::to_integer<std::uint8_t>(body[39U]);
    if (availability >
            static_cast<std::uint8_t>(
                ClusterSyncStatusAvailability::ConfigurationMismatch) ||
        board >
            static_cast<std::uint8_t>(ClusterSyncDeviceAvailability::Failed) ||
        reference > static_cast<std::uint8_t>(
                        ClusterSyncReferenceState::Unsupported) ||
        (flags & ~3U) != 0U || output_count > max_cluster_sync_outputs ||
        detail_length > max_cluster_sync_detail_bytes) {
        return ResponseParse::Protocol;
    }
    const std::size_t tag_offset = body.size() - digest_bytes;
    if (tag_offset != sync_status_fixed_body_bytes + detail_length +
                          output_count * sync_status_output_bytes) {
        return ResponseParse::Protocol;
    }
    const auto without_tag = body.first(tag_offset);
    const auto received_tag = body.last(digest_bytes);
    const auto expected_tag =
        hmac(secret, sync_status_response_mac_input(without_tag, nonce));
    if (!constant_time_equal(received_tag, expected_tag)) {
        return ResponseParse::Authentication;
    }

    ClusterSyncStatus decoded{};
    decoded.availability =
        static_cast<ClusterSyncStatusAvailability>(availability);
    decoded.board = static_cast<ClusterSyncDeviceAvailability>(board);
    decoded.reference = static_cast<ClusterSyncReferenceState>(reference);
    decoded.node_index = get_u32(body, 8U);
    decoded.sample_generation = get_u64(body, 12U);
    decoded.loss_of_sync_events = get_u64(body, 28U);
    decoded.simulated = (flags & 1U) != 0U;
    decoded.truncated = (flags & 2U) != 0U;
    std::size_t cursor = sync_status_fixed_body_bytes;
    if (!parse_bounded_text(body, tag_offset, cursor, detail_length,
                            max_cluster_sync_detail_bytes, decoded.detail)) {
        return ResponseParse::Protocol;
    }
    decoded.outputs.reserve(output_count);
    for (std::size_t index = 0U; index < output_count; ++index) {
        const auto record = body.subspan(cursor, sync_status_output_bytes);
        const auto lock = std::to_integer<std::uint8_t>(record[32U]);
        const auto timing_reported =
            std::to_integer<std::uint8_t>(record[33U]);
        if (lock >
                static_cast<std::uint8_t>(ClusterSyncLockState::Unsupported) ||
            timing_reported > 1U || get_u16(record, 34U) != 0U) {
            return ResponseParse::Protocol;
        }
        ClusterSyncOutputStatus status{};
        status.adapter_id = get_u64(record, 0U);
        status.target_id = get_u32(record, 8U);
        status.connector_instance = get_u32(record, 12U);
        status.width = get_u32(record, 16U);
        status.height = get_u32(record, 20U);
        status.refresh_numerator = get_u32(record, 24U);
        status.refresh_denominator = get_u32(record, 28U);
        status.lock = static_cast<ClusterSyncLockState>(lock);
        status.timing_reported = timing_reported != 0U;
        if ((status.width == 0U) != (status.height == 0U) ||
            (status.refresh_numerator == 0U) !=
                (status.refresh_denominator == 0U)) {
            return ResponseParse::Protocol;
        }
        decoded.outputs.push_back(status);
        cursor += sync_status_output_bytes;
    }
    if (cursor != tag_offset) {
        return ResponseParse::Protocol;
    }
    if (decoded.availability != ClusterSyncStatusAvailability::Available) {
        // A non-available reply must disclose nothing about physical timing.
        const bool disclosed = !decoded.outputs.empty() || decoded.simulated ||
                               decoded.sample_generation != 0U ||
                               decoded.loss_of_sync_events != 0U;
        if (disclosed) {
            return ResponseParse::Protocol;
        }
    }
    output = std::move(decoded);
    return ResponseParse::Ok;
}

[[nodiscard]] std::vector<std::byte> node_log_request_packet(
    std::string_view secret, core::u32 node_index, std::uint16_t max_lines,
    core::u64 request_id, std::span<const std::byte, nonce_bytes> nonce) {
    std::vector<std::byte> body;
    body.reserve(84U);
    put_bytes(body, protocol_magic);
    body.push_back(static_cast<std::byte>(protocol_version));
    body.push_back(static_cast<std::byte>(node_log_request_kind));
    put_u16(body, max_lines);
    put_u32(body, node_index);
    put_u64(body, request_id);
    put_bytes(body, nonce);
    put_bytes(body, hmac(secret, node_log_request_mac_input(
                                     node_index, max_lines, request_id,
                                     nonce)));
    return framed(std::move(body));
}

struct ParsedNodeLogRequest final {
    core::u32 node_index{};
    std::uint16_t max_lines{};
    core::u64 request_id{};
    std::array<std::byte, digest_bytes> tag{};
};

[[nodiscard]] bool parse_node_log_request(
    std::span<const std::byte> packet,
    std::span<const std::byte, nonce_bytes> expected_nonce,
    ParsedNodeLogRequest& output) noexcept {
    if (packet.size() != prefix_bytes + 84U) {
        return false;
    }
    const auto body = packet.subspan(prefix_bytes);
    if (!header_is(body, node_log_request_kind)) {
        return false;
    }
    const auto nonce = body.subspan(20U, nonce_bytes);
    if (!constant_time_equal(nonce, expected_nonce)) {
        return false;
    }
    output.max_lines = get_u16(body, 6U);
    output.node_index = get_u32(body, 8U);
    output.request_id = get_u64(body, 12U);
    std::copy(body.begin() + 52, body.end(), output.tag.begin());
    return output.max_lines != 0U &&
           output.max_lines <= max_cluster_node_log_lines;
}

[[nodiscard]] ClusterNodeLog failed_node_log(core::u32 node_index,
                                             std::string detail) {
    ClusterNodeLog log{};
    log.availability = ClusterNodeLogAvailability::Failed;
    log.node_index = node_index;
    log.detail = std::move(detail);
    return log;
}

// Clamps everything a provider could get wrong before it reaches the wire:
// text is sanitized rather than rejected, each line is cut to its byte limit,
// and the oldest lines go first when the reply would exceed its budget.
void normalize_node_log(ClusterNodeLog& log, core::u32 node_index,
                        std::size_t max_lines) {
    log.node_index = node_index;
    if (static_cast<std::uint8_t>(log.availability) >
        static_cast<std::uint8_t>(
            ClusterNodeLogAvailability::ConfigurationMismatch)) {
        log = failed_node_log(node_index, "invalid node log state");
    }
    log.detail = sanitized_operator_text(log.detail);
    truncate_utf8(log.detail, max_cluster_node_log_detail_bytes,
                  log.truncated);
    if (log.availability != ClusterNodeLogAvailability::Available) {
        log.lines.clear();
        log.previous_run_lines = 0U;
        log.dropped_bytes = 0U;
        return;
    }
    max_lines = std::clamp(max_lines, std::size_t{1U},
                           max_cluster_node_log_lines);
    log.previous_run_lines = static_cast<core::u32>(
        std::min<std::size_t>(log.previous_run_lines, log.lines.size()));
    const std::size_t first = log.lines.size() > max_lines
        ? log.lines.size() - max_lines
        : 0U;
    std::size_t total{};
    std::size_t kept_from = log.lines.size();
    for (std::size_t index = log.lines.size(); index > first; --index) {
        std::string& line = log.lines[index - 1U];
        line = sanitized_operator_text(line);
        truncate_utf8(line, max_cluster_node_log_line_bytes, log.truncated);
        if (total + line.size() > max_cluster_node_log_text_bytes) {
            break;
        }
        total += line.size();
        kept_from = index - 1U;
    }
    if (kept_from > 0U) {
        log.truncated = true;
        log.lines.erase(log.lines.begin(),
                        log.lines.begin() +
                            static_cast<std::ptrdiff_t>(kept_from));
        log.previous_run_lines = static_cast<core::u32>(
            log.previous_run_lines > kept_from
                ? log.previous_run_lines - kept_from
                : 0U);
    }
}

constexpr std::size_t node_log_fixed_body_bytes = 36U;

[[nodiscard]] std::vector<std::byte> node_log_response_packet(
    std::string_view secret, ClusterNodeLog log, std::size_t max_lines,
    core::u64 request_id, std::span<const std::byte, nonce_bytes> nonce) {
    normalize_node_log(log, log.node_index, max_lines);
    std::size_t text_bytes{};
    for (const std::string& line : log.lines) {
        text_bytes += 2U + line.size();
    }
    std::vector<std::byte> body;
    body.reserve(node_log_fixed_body_bytes + log.detail.size() + text_bytes +
                 digest_bytes);
    put_bytes(body, protocol_magic);
    body.push_back(static_cast<std::byte>(protocol_version));
    body.push_back(static_cast<std::byte>(node_log_response_kind));
    body.push_back(static_cast<std::byte>(log.availability));
    body.push_back(static_cast<std::byte>(log.truncated ? 1U : 0U));
    put_u32(body, log.node_index);
    put_u64(body, request_id);
    put_u64(body, log.dropped_bytes);
    put_u32(body, log.previous_run_lines);
    put_u16(body, static_cast<std::uint16_t>(log.lines.size()));
    body.push_back(static_cast<std::byte>(log.detail.size()));
    body.push_back(std::byte{0});
    put_text(body, log.detail);
    for (const std::string& line : log.lines) {
        put_u16(body, static_cast<std::uint16_t>(line.size()));
        put_text(body, line);
    }
    put_bytes(body, hmac(secret, node_log_response_mac_input(body, nonce)));
    return framed(std::move(body));
}

[[nodiscard]] ResponseParse parse_node_log_response(
    std::span<const std::byte> packet, std::string_view secret,
    core::u64 expected_request_id,
    std::span<const std::byte, nonce_bytes> nonce, ClusterNodeLog& output) {
    if (packet.size() <
            prefix_bytes + node_log_fixed_body_bytes + digest_bytes ||
        packet.size() > max_cluster_node_log_message_bytes) {
        return ResponseParse::Protocol;
    }
    const auto body = packet.subspan(prefix_bytes);
    if (!header_is(body, node_log_response_kind) ||
        get_u64(body, 12U) != expected_request_id) {
        return ResponseParse::Protocol;
    }
    const auto availability = std::to_integer<std::uint8_t>(body[6U]);
    const auto flags = std::to_integer<std::uint8_t>(body[7U]);
    const std::size_t line_count = get_u16(body, 32U);
    const std::size_t detail_length = std::to_integer<std::uint8_t>(body[34U]);
    if (availability >
            static_cast<std::uint8_t>(
                ClusterNodeLogAvailability::ConfigurationMismatch) ||
        (flags & ~1U) != 0U || line_count > max_cluster_node_log_lines ||
        detail_length > max_cluster_node_log_detail_bytes ||
        std::to_integer<std::uint8_t>(body[35U]) != 0U) {
        return ResponseParse::Protocol;
    }
    const std::size_t tag_offset = body.size() - digest_bytes;
    const auto without_tag = body.first(tag_offset);
    const auto received_tag = body.last(digest_bytes);
    const auto expected_tag =
        hmac(secret, node_log_response_mac_input(without_tag, nonce));
    if (!constant_time_equal(received_tag, expected_tag)) {
        return ResponseParse::Authentication;
    }

    ClusterNodeLog decoded{};
    decoded.availability =
        static_cast<ClusterNodeLogAvailability>(availability);
    decoded.truncated = (flags & 1U) != 0U;
    decoded.node_index = get_u32(body, 8U);
    decoded.dropped_bytes = get_u64(body, 20U);
    decoded.previous_run_lines = get_u32(body, 28U);
    std::size_t cursor = node_log_fixed_body_bytes;
    if (!parse_bounded_text(body, tag_offset, cursor, detail_length,
                            max_cluster_node_log_detail_bytes,
                            decoded.detail)) {
        return ResponseParse::Protocol;
    }
    decoded.lines.reserve(line_count);
    std::size_t text_bytes{};
    for (std::size_t index = 0U; index < line_count; ++index) {
        if (cursor + 2U > tag_offset) {
            return ResponseParse::Protocol;
        }
        const std::size_t length = get_u16(body, cursor);
        cursor += 2U;
        std::string line;
        if (!parse_bounded_text(body, tag_offset, cursor, length,
                                max_cluster_node_log_line_bytes, line)) {
            return ResponseParse::Protocol;
        }
        text_bytes += line.size();
        decoded.lines.push_back(std::move(line));
    }
    if (cursor != tag_offset ||
        text_bytes > max_cluster_node_log_text_bytes ||
        decoded.previous_run_lines > decoded.lines.size()) {
        return ResponseParse::Protocol;
    }
    if (decoded.availability != ClusterNodeLogAvailability::Available &&
        (!decoded.lines.empty() || decoded.dropped_bytes != 0U)) {
        // A non-available reply must disclose nothing from the log.
        return ResponseParse::Protocol;
    }
    output = std::move(decoded);
    return ResponseParse::Ok;
}

[[nodiscard]] bool random_nonce(
    std::array<std::byte, nonce_bytes>& output) noexcept {
#if defined(_WIN32)
    return BCryptGenRandom(
               nullptr, reinterpret_cast<PUCHAR>(output.data()),
               static_cast<ULONG>(output.size()),
               BCRYPT_USE_SYSTEM_PREFERRED_RNG) == 0;
#elif defined(__linux__)
    std::size_t offset{};
    while (offset < output.size()) {
        const ssize_t received = getrandom(output.data() + offset,
                                           output.size() - offset, 0U);
        if (received > 0) {
            offset += static_cast<std::size_t>(received);
            continue;
        }
        if (received < 0 && errno == EINTR) {
            continue;
        }
        return false;
    }
    return true;
#elif defined(__APPLE__) || defined(__FreeBSD__) || defined(__OpenBSD__) || \
    defined(__NetBSD__)
    arc4random_buf(output.data(), output.size());
    return true;
#else
    // Fail closed on an unported platform rather than silently substituting a
    // deterministic or implementation-defined random source for an auth nonce.
    static_cast<void>(output);
    return false;
#endif
}

[[nodiscard]] ClusterLifecycleClientError transport_error(
    const FramedStreamError& error) noexcept {
    return ClusterLifecycleClientError{
        error.code == FramedStreamErrorCode::TimedOut
            ? ClusterLifecycleClientErrorCode::TimedOut
            : (error.code == FramedStreamErrorCode::AllocationFailed
                   ? ClusterLifecycleClientErrorCode::AllocationFailed
                   : ClusterLifecycleClientErrorCode::Transport),
        error.system_error};
}

[[nodiscard]] core::Result<asio::ip::tcp::socket,
                           ClusterLifecycleClientError>
connect_with_timeout(const asio::ip::tcp::endpoint& endpoint,
                     std::chrono::milliseconds timeout,
                     asio::io_context& context,
                     std::stop_token stop = {}) {
    using Result = core::Result<asio::ip::tcp::socket,
                                ClusterLifecycleClientError>;
    if (stop.stop_requested()) {
        return Result::failure(
            {ClusterLifecycleClientErrorCode::Cancelled, {}});
    }
    asio::ip::tcp::socket socket{context};
    std::error_code open_error;
    socket.open(endpoint.protocol(), open_error);
    if (open_error) {
        return Result::failure({ClusterLifecycleClientErrorCode::OpenFailed,
                                open_error});
    }
    bool complete = false;
    std::error_code connect_error;
    socket.async_connect(endpoint, [&](const std::error_code& error) {
        connect_error = error;
        complete = true;
    });
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    bool timed_out = false;
    bool cancelled = false;
    while (!complete) {
        if (!cancelled && stop.stop_requested()) {
            cancelled = true;
            socket.close(open_error);
        }
        if (!timed_out && std::chrono::steady_clock::now() >= deadline) {
            timed_out = true;
            socket.close(open_error);
        }
        static_cast<void>(context.run_for(connect_poll_interval));
        if (context.stopped() && !complete) {
            context.restart();
        }
    }
    if (cancelled) {
        return Result::failure(
            {ClusterLifecycleClientErrorCode::Cancelled, {}});
    }
    if (timed_out) {
        return Result::failure(
            {ClusterLifecycleClientErrorCode::TimedOut, {}});
    }
    if (connect_error) {
        return Result::failure(
            {ClusterLifecycleClientErrorCode::ConnectFailed, connect_error});
    }
    return Result::success(std::move(socket));
}

} // namespace

std::string lifecycle_key_from_password(std::string_view password) {
    // PBKDF2-HMAC-SHA256, one 32-byte block (RFC 8018 section 5.2). The salt
    // is fixed rather than random because both ends must derive the same key
    // from nothing but the password; it names this protocol so the derived
    // key is useless anywhere else.
    constexpr std::string_view salt{"media-server lifecycle password v1"};
    std::vector<std::byte> first;
    first.reserve(salt.size() + 4U);
    put_bytes(first, std::as_bytes(std::span{salt}));
    // INT(1): the block index, big-endian.
    first.insert(first.end(),
                 {std::byte{0x00}, std::byte{0x00}, std::byte{0x00},
                  std::byte{0x01}});
    auto block = hmac(password, first);
    auto derived = block;
    for (std::uint32_t round = 1U; round < lifecycle_password_iterations;
         ++round) {
        block = hmac(password, block);
        for (std::size_t index = 0U; index < derived.size(); ++index) {
            derived[index] ^= block[index];
        }
    }
    constexpr std::string_view digits{"0123456789abcdef"};
    std::string key;
    key.reserve(derived.size() * 2U);
    for (const std::byte value : derived) {
        const auto bits = std::to_integer<unsigned>(value);
        key.push_back(digits[bits >> 4U]);
        key.push_back(digits[bits & 0x0fU]);
    }
    return key;
}

bool lifecycle_key_is_unsecured(std::string_view key) {
    static const std::string unsecured = lifecycle_key_from_password({});
    return key == unsecured;
}

namespace detail {

bool cluster_lifecycle_crypto_known_answer() noexcept {
    // RFC 4231, test case 1: HMAC-SHA256 with a 20-byte 0x0b key.
    const std::string secret(20U, static_cast<char>(0x0b));
    constexpr std::string_view data{"Hi There"};
    constexpr std::array<std::byte, digest_bytes> expected{
        std::byte{0xb0}, std::byte{0x34}, std::byte{0x4c}, std::byte{0x61},
        std::byte{0xd8}, std::byte{0xdb}, std::byte{0x38}, std::byte{0x53},
        std::byte{0x5c}, std::byte{0xa8}, std::byte{0xaf}, std::byte{0xce},
        std::byte{0xaf}, std::byte{0x0b}, std::byte{0xf1}, std::byte{0x2b},
        std::byte{0x88}, std::byte{0x1d}, std::byte{0xc2}, std::byte{0x00},
        std::byte{0xc9}, std::byte{0x83}, std::byte{0x3d}, std::byte{0xa7},
        std::byte{0x26}, std::byte{0xe9}, std::byte{0x37}, std::byte{0x6c},
        std::byte{0x2e}, std::byte{0x32}, std::byte{0xcf}, std::byte{0xf7}};
    const auto actual = hmac(secret, std::as_bytes(std::span{data}));
    return constant_time_equal(actual, expected);
}

struct AtomicClusterLifecycleCounters final {
    std::atomic_uint64_t accepted_connections{};
    std::atomic_uint64_t authenticated_requests{};
    std::atomic_uint64_t authentication_failures{};
    std::atomic_uint64_t malformed_requests{};
    std::atomic_uint64_t config_mismatches{};
    std::atomic_uint64_t completed_requests{};
    std::atomic_uint64_t cancelled_requests{};
};

class ClusterLifecycleServiceState final {
public:
    ClusterLifecycleServiceState(ClusterLifecycleServiceConfig configured,
                                 ClusterProcessHost& process_host,
                                 ClusterMachineInfoProvider* inventory_provider,
                                 ClusterAssetReadinessProvider*
                                     readiness_provider,
                                 ClusterSyncStatusProvider* sync_provider,
                                 ClusterNodeLogProvider* log_provider)
        : config(std::move(configured)), host(&process_host),
          machine_info(inventory_provider),
          asset_readiness(readiness_provider), sync_status(sync_provider),
          node_log(log_provider), acceptor(context) {
    }

    void handle(asio::ip::tcp::socket socket) noexcept {
        try {
            handle_impl(std::move(socket));
        } catch (const std::bad_alloc&) {
            counters.malformed_requests.fetch_add(1U,
                                                  std::memory_order_relaxed);
        } catch (...) {
            counters.malformed_requests.fetch_add(1U,
                                                  std::memory_order_relaxed);
        }
    }

    void handle_impl(asio::ip::tcp::socket socket) {
        // One limit covers both directions, so it must admit the largest
        // reply this listener sends: a node log. Requests stay small (fixed
        // sizes are checked exactly), and the bounded worker pool caps how
        // many such buffers exist at once.
        TcpFramedStream stream{
            std::move(socket),
            FramedStreamLimits{std::max(max_cluster_machine_info_message_bytes,
                                        max_cluster_node_log_message_bytes),
                               config.handshake_timeout,
                               config.handshake_timeout,
                               config.write_timeout}};
        std::array<std::byte, nonce_bytes> nonce{};
        if (!random_nonce(nonce)) {
            return;
        }
        const auto challenge = challenge_packet(nonce);
        if (!stream.send(challenge)) {
            return;
        }
        auto received = stream.receive();
        if (!received) {
            return;
        }
        const auto packet = std::span<const std::byte>{received.value()};
        if (packet.size() < prefix_bytes + 6U) {
            counters.malformed_requests.fetch_add(1U, std::memory_order_relaxed);
            return;
        }
        const auto body = packet.subspan(prefix_bytes);
        // A render machine's agent has no node index of its own: it serves
        // whichever slot the Director's card for it has, so a request is
        // answered as the node it names. Every request kind carries the node
        // index at the same offset, and the request is still authenticated.
        const core::u32 owned_node_index =
            config.node_index == any_lifecycle_node_index && body.size() >= 12U
                ? get_u32(body, 8U)
                : config.node_index;
        if (header_is(body, request_kind)) {
            ParsedRequest request{};
            if (!parse_request(packet, nonce, request)) {
                counters.malformed_requests.fetch_add(
                    1U, std::memory_order_relaxed);
                return;
            }
            const auto mac_input = request_mac_input(
                request.node_index, request.command, request.request_id, nonce);
            const auto expected_tag = hmac(config.shared_secret, mac_input);
            if (!constant_time_equal(request.tag, expected_tag)) {
                counters.authentication_failures.fetch_add(
                    1U, std::memory_order_relaxed);
                const ClusterLifecycleReply rejected{
                    ClusterLifecycleOutcome::Failed,
                    ClusterProcessState::Faulted,
                    owned_node_index,
                    0U,
                    "authentication failed"};
                static_cast<void>(stream.send(response_packet(
                    config.shared_secret, rejected, request.request_id, nonce)));
                return;
            }
            counters.authenticated_requests.fetch_add(
                1U, std::memory_order_relaxed);
            ClusterLifecycleReply reply{};
            if (request.node_index != owned_node_index) {
                counters.config_mismatches.fetch_add(
                    1U, std::memory_order_relaxed);
                reply = ClusterLifecycleReply{
                    ClusterLifecycleOutcome::ConfigMismatch,
                    ClusterProcessState::Faulted,
                    owned_node_index,
                    0U,
                    "listener owns a different node index"};
            } else {
                // Process transitions remain strictly ordered even though
                // unrelated connections are serviced concurrently.
                const std::lock_guard host_lock{host_mutex};
                reply = host->apply(request.command);
                reply.node_index = owned_node_index;
                counters.completed_requests.fetch_add(
                    1U, std::memory_order_relaxed);
            }
            static_cast<void>(stream.send(response_packet(
                config.shared_secret, std::move(reply), request.request_id,
                nonce)));
            return;
        }

        if (header_is(body, machine_info_request_kind)) {
            ParsedMachineInfoRequest request{};
            if (!parse_machine_info_request(packet, nonce, request)) {
                counters.malformed_requests.fetch_add(
                    1U, std::memory_order_relaxed);
                return;
            }
            const auto mac_input = machine_info_request_mac_input(
                request.node_index, request.request_id, nonce);
            const auto expected_tag = hmac(config.shared_secret, mac_input);
            if (!constant_time_equal(request.tag, expected_tag)) {
                counters.authentication_failures.fetch_add(
                    1U, std::memory_order_relaxed);
                auto rejected = failed_machine_info(
                    request.node_index, "authentication failed");
                static_cast<void>(stream.send(machine_info_response_packet(
                    config.shared_secret, std::move(rejected),
                    request.request_id, nonce)));
                return;
            }
            counters.authenticated_requests.fetch_add(
                1U, std::memory_order_relaxed);
            ClusterMachineInfo reply{};
            if (request.node_index != owned_node_index) {
                counters.config_mismatches.fetch_add(
                    1U, std::memory_order_relaxed);
                reply = mismatch_machine_info(owned_node_index);
            } else if (machine_info == nullptr) {
                reply = unavailable_machine_info(owned_node_index);
                counters.completed_requests.fetch_add(
                    1U, std::memory_order_relaxed);
            } else {
                const std::lock_guard inventory_lock{machine_info_mutex};
                const auto sample = machine_info->snapshot();
                reply = sample != nullptr
                    ? *sample
                    : failed_machine_info(owned_node_index,
                                          "machine inventory snapshot missing");
                static_cast<void>(normalize_machine_info(reply,
                                                         owned_node_index));
                counters.completed_requests.fetch_add(
                    1U, std::memory_order_relaxed);
            }
            static_cast<void>(stream.send(machine_info_response_packet(
                config.shared_secret, std::move(reply), request.request_id,
                nonce)));
            return;
        }

        if (header_is(body, sync_status_request_kind)) {
            ParsedSyncStatusRequest request{};
            if (!parse_sync_status_request(packet, nonce, request)) {
                counters.malformed_requests.fetch_add(
                    1U, std::memory_order_relaxed);
                return;
            }
            const auto mac_input = sync_status_request_mac_input(
                request.node_index, request.request_id, nonce);
            const auto expected_tag = hmac(config.shared_secret, mac_input);
            if (!constant_time_equal(request.tag, expected_tag)) {
                counters.authentication_failures.fetch_add(
                    1U, std::memory_order_relaxed);
                auto rejected = failed_sync_status(request.node_index,
                                                   "authentication failed");
                static_cast<void>(stream.send(sync_status_response_packet(
                    config.shared_secret, std::move(rejected),
                    request.request_id, nonce)));
                return;
            }
            counters.authenticated_requests.fetch_add(
                1U, std::memory_order_relaxed);
            ClusterSyncStatus reply{};
            if (request.node_index != owned_node_index) {
                counters.config_mismatches.fetch_add(
                    1U, std::memory_order_relaxed);
                reply = mismatch_sync_status(owned_node_index);
            } else if (sync_status == nullptr) {
                reply = unavailable_sync_status(owned_node_index);
                counters.completed_requests.fetch_add(
                    1U, std::memory_order_relaxed);
            } else {
                const std::lock_guard sync_lock{sync_status_mutex};
                const auto sample = sync_status->snapshot();
                reply = sample != nullptr
                    ? *sample
                    : failed_sync_status(owned_node_index,
                                         "sync status snapshot missing");
                normalize_sync_status(reply, owned_node_index);
                counters.completed_requests.fetch_add(
                    1U, std::memory_order_relaxed);
            }
            static_cast<void>(stream.send(sync_status_response_packet(
                config.shared_secret, std::move(reply), request.request_id,
                nonce)));
            return;
        }

        if (header_is(body, node_log_request_kind)) {
            ParsedNodeLogRequest request{};
            if (!parse_node_log_request(packet, nonce, request)) {
                counters.malformed_requests.fetch_add(
                    1U, std::memory_order_relaxed);
                return;
            }
            const auto mac_input = node_log_request_mac_input(
                request.node_index, request.max_lines, request.request_id,
                nonce);
            const auto expected_tag = hmac(config.shared_secret, mac_input);
            if (!constant_time_equal(request.tag, expected_tag)) {
                counters.authentication_failures.fetch_add(
                    1U, std::memory_order_relaxed);
                static_cast<void>(stream.send(node_log_response_packet(
                    config.shared_secret,
                    failed_node_log(request.node_index,
                                    "authentication failed"),
                    request.max_lines, request.request_id, nonce)));
                return;
            }
            counters.authenticated_requests.fetch_add(
                1U, std::memory_order_relaxed);
            ClusterNodeLog reply{};
            if (request.node_index != owned_node_index) {
                counters.config_mismatches.fetch_add(
                    1U, std::memory_order_relaxed);
                reply.availability =
                    ClusterNodeLogAvailability::ConfigurationMismatch;
                reply.detail = "listener owns a different node index";
            } else if (node_log == nullptr) {
                reply.availability = ClusterNodeLogAvailability::Unavailable;
                reply.detail = "this agent keeps no render process log";
                counters.completed_requests.fetch_add(
                    1U, std::memory_order_relaxed);
            } else {
                // One reader at a time; a second request fails fast rather
                // than holding a worker the lifecycle commands need.
                std::unique_lock log_lock{node_log_mutex, std::try_to_lock};
                reply = log_lock.owns_lock()
                    ? node_log->tail(request.max_lines)
                    : failed_node_log(owned_node_index,
                                      "another log request is in progress");
                counters.completed_requests.fetch_add(
                    1U, std::memory_order_relaxed);
            }
            reply.node_index = owned_node_index;
            static_cast<void>(stream.send(node_log_response_packet(
                config.shared_secret, std::move(reply), request.max_lines,
                request.request_id, nonce)));
            return;
        }

        if (header_is(body, asset_readiness_request_kind)) {
            ParsedAssetReadinessRequest request{};
            if (!parse_asset_readiness_request(packet, nonce, request)) {
                counters.malformed_requests.fetch_add(
                    1U, std::memory_order_relaxed);
                return;
            }
            const auto without_tag = body.first(body.size() - digest_bytes);
            const auto expected_tag = hmac(
                config.shared_secret,
                asset_readiness_request_mac_input(without_tag, nonce));
            if (!constant_time_equal(request.tag, expected_tag)) {
                counters.authentication_failures.fetch_add(
                    1U, std::memory_order_relaxed);
                ClusterAssetReadinessReply rejected{};
                rejected.availability =
                    ClusterAssetReadinessAvailability::Failed;
                rejected.node_index = request.node_index;
                static_cast<void>(stream.send(asset_readiness_response_packet(
                    config.shared_secret, std::move(rejected),
                    request.request_id, nonce)));
                return;
            }
            counters.authenticated_requests.fetch_add(
                1U, std::memory_order_relaxed);
            const std::stop_token readiness_stop =
                asset_readiness_stop.get_token();
            ClusterAssetReadinessReply reply{};
            reply.node_index = owned_node_index;
            if (request.node_index != owned_node_index) {
                counters.config_mismatches.fetch_add(
                    1U, std::memory_order_relaxed);
                reply.availability = ClusterAssetReadinessAvailability::
                    ConfigurationMismatch;
            } else if (asset_readiness == nullptr) {
                reply.availability =
                    ClusterAssetReadinessAvailability::Unavailable;
                counters.completed_requests.fetch_add(
                    1U, std::memory_order_relaxed);
            } else {
                if (readiness_stop.stop_requested()) {
                    counters.cancelled_requests.fetch_add(
                        1U, std::memory_order_relaxed);
                    return;
                }
                // At most one worker may enter a non-thread-safe provider.
                // Never let additional readiness connections wait on that
                // worker: fail them fast so lifecycle capacity is preserved.
                std::unique_lock readiness_lock{
                    asset_readiness_mutex, std::try_to_lock};
                if (!readiness_lock.owns_lock()) {
                    reply.availability =
                        ClusterAssetReadinessAvailability::Failed;
                } else {
                    reply.availability =
                        ClusterAssetReadinessAvailability::Available;
                    reply.entries.reserve(request.requirements.size());
                    bool cancelled = false;
                    for (const ClusterAssetRequirement& requirement :
                         request.requirements) {
                        if (readiness_stop.stop_requested()) {
                            cancelled = true;
                            break;
                        }
                        const auto state = asset_readiness->probe(
                            requirement, readiness_stop);
                        if (readiness_stop.stop_requested()) {
                            cancelled = true;
                            break;
                        }
                        if (!state.has_value()) {
                            reply.availability =
                                ClusterAssetReadinessAvailability::Failed;
                            reply.entries.clear();
                            break;
                        }
                        reply.entries.push_back(
                            ClusterAssetReadinessEntry{requirement.source,
                                                       *state});
                    }
                    if (cancelled) {
                        counters.cancelled_requests.fetch_add(
                            1U, std::memory_order_relaxed);
                        return;
                    }
                }
                if (readiness_stop.stop_requested()) {
                    counters.cancelled_requests.fetch_add(
                        1U, std::memory_order_relaxed);
                    return;
                }
                counters.completed_requests.fetch_add(
                    1U, std::memory_order_relaxed);
            }
            static_cast<void>(stream.send(asset_readiness_response_packet(
                config.shared_secret, std::move(reply), request.request_id,
                nonce)));
            return;
        }

        counters.malformed_requests.fetch_add(1U, std::memory_order_relaxed);
    }

    void accept_loop() noexcept {
        while (!stop_requested.load(std::memory_order_acquire)) {
            asio::ip::tcp::socket socket{context};
            std::error_code error;
            acceptor.accept(socket, error);
            if (!error) {
                counters.accepted_connections.fetch_add(
                    1U, std::memory_order_relaxed);
                bool admitted = false;
                {
                    const std::lock_guard lock{queue_mutex};
                    if (!stop_requested.load(std::memory_order_acquire) &&
                        pending_connections.size() <
                            config.max_pending_connections) {
                        pending_connections.push_back(std::move(socket));
                        admitted = true;
                    }
                }
                if (admitted) {
                    queue_changed.notify_one();
                }
                continue;
            }
            if (stop_requested.load(std::memory_order_acquire)) {
                break;
            }
            if (error == asio::error::would_block ||
                error == asio::error::try_again) {
                // Wait for a connection rather than sleeping between polls.
                // The shortest sleep really costs a scheduler quantum -- about
                // 15.6 ms at the default Windows timer resolution -- and that
                // quantum landed on every connection this service accepted.
                if (detail::wait_for_socket(
                        acceptor.native_handle(),
                        detail::WaitDirection::Read,
                        accept_wait_slice)
                    == detail::WaitOutcome::Unavailable) {
                    std::this_thread::sleep_for(accept_poll_interval);
                }
                continue;
            }
            std::this_thread::sleep_for(accept_poll_interval);
        }
        running.store(false, std::memory_order_release);
    }

    void worker_loop() noexcept {
        for (;;) {
            std::optional<asio::ip::tcp::socket> socket;
            {
                std::unique_lock lock{queue_mutex};
                queue_changed.wait(lock, [&] {
                    return stop_requested.load(std::memory_order_acquire) ||
                        !pending_connections.empty();
                });
                if (stop_requested.load(std::memory_order_acquire)) {
                    return;
                }
                socket.emplace(std::move(pending_connections.front()));
                pending_connections.pop_front();
            }
            handle(std::move(*socket));
        }
    }

    ClusterLifecycleServiceConfig config;
    ClusterProcessHost* host{};
    ClusterMachineInfoProvider* machine_info{};
    ClusterAssetReadinessProvider* asset_readiness{};
    ClusterSyncStatusProvider* sync_status{};
    ClusterNodeLogProvider* node_log{};
    asio::io_context context;
    asio::ip::tcp::acceptor acceptor;
    std::thread accept_thread;
    std::vector<std::thread> connection_workers;
    std::mutex queue_mutex;
    std::condition_variable queue_changed;
    std::deque<asio::ip::tcp::socket> pending_connections;
    std::mutex host_mutex;
    std::mutex machine_info_mutex;
    std::mutex sync_status_mutex;
    std::mutex node_log_mutex;
    std::mutex asset_readiness_mutex;
    std::stop_source asset_readiness_stop;
    std::atomic_bool stop_requested{};
    std::atomic_bool running{};
    mutable std::mutex endpoint_mutex;
    std::optional<asio::ip::tcp::endpoint> endpoint;
    AtomicClusterLifecycleCounters counters;
};

} // namespace detail

ClusterLifecycleService::ClusterLifecycleService(
    ClusterLifecycleServiceConfig config, ClusterProcessHost& host,
    ClusterMachineInfoProvider* machine_info,
    ClusterAssetReadinessProvider* asset_readiness,
    ClusterSyncStatusProvider* sync_status, ClusterNodeLogProvider* node_log)
    : state_(std::make_unique<detail::ClusterLifecycleServiceState>(
          std::move(config), host, machine_info, asset_readiness,
          sync_status, node_log)) {
}

ClusterLifecycleService::~ClusterLifecycleService() {
    stop();
}

bool ClusterLifecycleService::valid_configuration(
    const ClusterLifecycleServiceConfig& config) noexcept {
    const auto zero = std::chrono::milliseconds::zero();
    const auto& address = config.bind_endpoint.address();
    return !address.is_multicast() &&
        (!address.is_v4() ||
         address.to_v4() != asio::ip::address_v4::broadcast()) &&
        valid_secret(config.shared_secret) && config.handshake_timeout > zero &&
        config.write_timeout > zero &&
        config.connection_worker_count >= 2U &&
        config.connection_worker_count <= 16U &&
        config.max_pending_connections > 0U &&
        config.max_pending_connections <= 256U;
}

core::Result<asio::ip::tcp::endpoint, ClusterLifecycleServiceError>
ClusterLifecycleService::start() {
    using Result = core::Result<asio::ip::tcp::endpoint,
                                ClusterLifecycleServiceError>;
    if (!valid_configuration(state_->config)) {
        return Result::failure(
            {ClusterLifecycleServiceErrorCode::InvalidConfiguration, {}});
    }
    bool expected = false;
    if (!state_->running.compare_exchange_strong(
            expected, true, std::memory_order_acq_rel,
            std::memory_order_acquire)) {
        return Result::failure(
            {ClusterLifecycleServiceErrorCode::AlreadyRunning, {}});
    }
    state_->stop_requested.store(false, std::memory_order_release);
    state_->asset_readiness_stop = std::stop_source{};
    std::error_code error;
    state_->acceptor.open(state_->config.bind_endpoint.protocol(), error);
    if (error) {
        state_->running.store(false, std::memory_order_release);
        return Result::failure(
            {ClusterLifecycleServiceErrorCode::OpenFailed, error});
    }
    state_->acceptor.set_option(asio::socket_base::reuse_address{true}, error);
    if (!error) {
        state_->acceptor.bind(state_->config.bind_endpoint, error);
    }
    if (error) {
        state_->acceptor.close();
        state_->running.store(false, std::memory_order_release);
        return Result::failure(
            {ClusterLifecycleServiceErrorCode::BindFailed, error});
    }
    state_->acceptor.listen(asio::socket_base::max_listen_connections, error);
    if (error) {
        state_->acceptor.close();
        state_->running.store(false, std::memory_order_release);
        return Result::failure(
            {ClusterLifecycleServiceErrorCode::ListenFailed, error});
    }
    state_->acceptor.non_blocking(true, error);
    if (error) {
        state_->acceptor.close();
        state_->running.store(false, std::memory_order_release);
        return Result::failure(
            {ClusterLifecycleServiceErrorCode::ListenFailed, error});
    }
    const auto endpoint = state_->acceptor.local_endpoint(error);
    if (error) {
        state_->acceptor.close();
        state_->running.store(false, std::memory_order_release);
        return Result::failure(
            {ClusterLifecycleServiceErrorCode::ListenFailed, error});
    }
    {
        const std::lock_guard lock{state_->endpoint_mutex};
        state_->endpoint = endpoint;
    }
    try {
        state_->connection_workers.reserve(
            state_->config.connection_worker_count);
        for (std::size_t index = 0U;
             index < state_->config.connection_worker_count; ++index) {
            state_->connection_workers.emplace_back(
                [state = state_.get()] { state->worker_loop(); });
        }
        state_->accept_thread = std::thread{
            [state = state_.get()] { state->accept_loop(); }};
    } catch (const std::bad_alloc&) {
        state_->stop_requested.store(true, std::memory_order_release);
        static_cast<void>(state_->asset_readiness_stop.request_stop());
        state_->acceptor.close();
        state_->queue_changed.notify_all();
        for (std::thread& worker : state_->connection_workers) {
            if (worker.joinable()) {
                worker.join();
            }
        }
        state_->connection_workers.clear();
        state_->running.store(false, std::memory_order_release);
        {
            const std::lock_guard lock{state_->endpoint_mutex};
            state_->endpoint.reset();
        }
        return Result::failure(
            {ClusterLifecycleServiceErrorCode::AllocationFailed, {}});
    } catch (const std::system_error& thread_error) {
        state_->stop_requested.store(true, std::memory_order_release);
        static_cast<void>(state_->asset_readiness_stop.request_stop());
        state_->acceptor.close();
        state_->queue_changed.notify_all();
        if (state_->accept_thread.joinable()) {
            state_->accept_thread.join();
        }
        for (std::thread& worker : state_->connection_workers) {
            if (worker.joinable()) {
                worker.join();
            }
        }
        state_->connection_workers.clear();
        state_->running.store(false, std::memory_order_release);
        {
            const std::lock_guard lock{state_->endpoint_mutex};
            state_->endpoint.reset();
        }
        return Result::failure({ClusterLifecycleServiceErrorCode::ThreadStartFailed,
                                thread_error.code()});
    }
    return Result::success(endpoint);
}

void ClusterLifecycleService::stop() noexcept {
    if (!state_) {
        return;
    }
    state_->stop_requested.store(true, std::memory_order_release);
    static_cast<void>(state_->asset_readiness_stop.request_stop());
    std::error_code ignored;
    state_->acceptor.close(ignored);
    {
        const std::lock_guard lock{state_->queue_mutex};
        state_->pending_connections.clear();
    }
    state_->queue_changed.notify_all();
    if (state_->accept_thread.joinable()) {
        state_->accept_thread.join();
    }
    for (std::thread& worker : state_->connection_workers) {
        if (worker.joinable()) {
            worker.join();
        }
    }
    state_->connection_workers.clear();
    state_->running.store(false, std::memory_order_release);
    const std::lock_guard lock{state_->endpoint_mutex};
    state_->endpoint.reset();
}

bool ClusterLifecycleService::running() const noexcept {
    return state_->running.load(std::memory_order_acquire);
}

std::optional<asio::ip::tcp::endpoint>
ClusterLifecycleService::local_endpoint() const noexcept {
    const std::lock_guard lock{state_->endpoint_mutex};
    return state_->endpoint;
}

ClusterLifecycleServiceCounters ClusterLifecycleService::counters() const noexcept {
    return ClusterLifecycleServiceCounters{
        state_->counters.accepted_connections.load(std::memory_order_relaxed),
        state_->counters.authenticated_requests.load(std::memory_order_relaxed),
        state_->counters.authentication_failures.load(std::memory_order_relaxed),
        state_->counters.malformed_requests.load(std::memory_order_relaxed),
        state_->counters.config_mismatches.load(std::memory_order_relaxed),
        state_->counters.completed_requests.load(std::memory_order_relaxed),
        state_->counters.cancelled_requests.load(std::memory_order_relaxed)};
}

bool valid_lifecycle_target(
    const asio::ip::tcp::endpoint& endpoint) noexcept {
    const auto& address = endpoint.address();
    return endpoint.port() != 0U && !address.is_unspecified() &&
        !address.is_multicast() &&
        (!address.is_v4() ||
         address.to_v4() != asio::ip::address_v4::broadcast());
}

std::optional<asio::ip::tcp::endpoint>
parse_lifecycle_endpoint(std::string_view text) noexcept {
    if (text.empty()) {
        return std::nullopt;
    }
    std::string_view address_text;
    std::string_view port_text;
    if (text.front() == '[') {
        const auto close = text.find(']');
        if (close == std::string_view::npos || close + 1U >= text.size() ||
            text[close + 1U] != ':') {
            return std::nullopt;
        }
        address_text = text.substr(1U, close - 1U);
        port_text = text.substr(close + 2U);
    } else {
        const auto colon = text.rfind(':');
        if (colon == std::string_view::npos ||
            text.find(':') != colon) {
            return std::nullopt;
        }
        address_text = text.substr(0U, colon);
        port_text = text.substr(colon + 1U);
    }
    if (address_text.empty() || port_text.empty() || port_text.size() > 5U) {
        return std::nullopt;
    }
    core::u32 port{};
    for (const char character : port_text) {
        if (character < '0' || character > '9') {
            return std::nullopt;
        }
        port = port * 10U + static_cast<core::u32>(character - '0');
        if (port > std::numeric_limits<std::uint16_t>::max()) {
            return std::nullopt;
        }
    }
    std::error_code error;
    const auto address = asio::ip::make_address(address_text, error);
    if (error) {
        return std::nullopt;
    }
    const asio::ip::tcp::endpoint endpoint{
        address, static_cast<std::uint16_t>(port)};
    return valid_lifecycle_target(endpoint)
        ? std::optional<asio::ip::tcp::endpoint>{endpoint}
        : std::nullopt;
}

core::Result<ClusterLifecycleReply, ClusterLifecycleClientError>
request_cluster_lifecycle(const asio::ip::tcp::endpoint& endpoint,
                          core::u32 node_index,
                          ClusterLifecycleCommand command,
                          const ClusterLifecycleClientConfig& config) {
    using Result = core::Result<ClusterLifecycleReply,
                                ClusterLifecycleClientError>;
    const auto zero = std::chrono::milliseconds::zero();
    if (!valid_lifecycle_target(endpoint) ||
        !valid_secret(config.shared_secret) || config.connect_timeout <= zero ||
        config.handshake_timeout <= zero || config.write_timeout <= zero) {
        return Result::failure(
            {ClusterLifecycleClientErrorCode::InvalidConfiguration, {}});
    }
    // The socket's executor refers to this context for its entire lifetime.
    // Keep it beside the framed stream rather than returning a socket backed
    // by a context that has already been destroyed.
    asio::io_context context;
    auto connected =
        connect_with_timeout(endpoint, config.connect_timeout, context);
    if (!connected) {
        return Result::failure(connected.error());
    }
    TcpFramedStream stream{
        std::move(connected).value(),
        FramedStreamLimits{max_cluster_machine_info_message_bytes,
                           config.handshake_timeout,
                           config.handshake_timeout, config.write_timeout}};
    auto challenge = stream.receive();
    if (!challenge) {
        return Result::failure(transport_error(challenge.error()));
    }
    std::array<std::byte, nonce_bytes> nonce{};
    if (!parse_challenge(challenge.value(), nonce)) {
        return Result::failure(
            {ClusterLifecycleClientErrorCode::Protocol, {}});
    }
    static std::atomic_uint64_t request_sequence{1U};
    const core::u64 request_id =
        request_sequence.fetch_add(1U, std::memory_order_relaxed);
    const auto request = request_packet(config.shared_secret, node_index,
                                        command, request_id, nonce);
    auto sent = stream.send(request);
    if (!sent) {
        return Result::failure(transport_error(sent.error()));
    }
    auto response = stream.receive();
    if (!response) {
        return Result::failure(transport_error(response.error()));
    }
    ClusterLifecycleReply reply{};
    switch (parse_response(response.value(), config.shared_secret, request_id,
                           nonce, reply)) {
    case ResponseParse::Ok:
        return Result::success(std::move(reply));
    case ResponseParse::Authentication:
        return Result::failure(
            {ClusterLifecycleClientErrorCode::AuthenticationFailed, {}});
    case ResponseParse::Protocol:
        return Result::failure(
            {ClusterLifecycleClientErrorCode::Protocol, {}});
    }
    return Result::failure(
        {ClusterLifecycleClientErrorCode::Protocol, {}});
}

core::Result<ClusterMachineInfo, ClusterLifecycleClientError>
request_cluster_machine_info(const asio::ip::tcp::endpoint& endpoint,
                             core::u32 node_index,
                             const ClusterLifecycleClientConfig& config) {
    using Result =
        core::Result<ClusterMachineInfo, ClusterLifecycleClientError>;
    const auto zero = std::chrono::milliseconds::zero();
    if (!valid_lifecycle_target(endpoint) ||
        !valid_secret(config.shared_secret) || config.connect_timeout <= zero ||
        config.handshake_timeout <= zero || config.write_timeout <= zero) {
        return Result::failure(
            {ClusterLifecycleClientErrorCode::InvalidConfiguration, {}});
    }

    asio::io_context context;
    auto connected =
        connect_with_timeout(endpoint, config.connect_timeout, context);
    if (!connected) {
        return Result::failure(connected.error());
    }
    TcpFramedStream stream{
        std::move(connected).value(),
        FramedStreamLimits{max_cluster_machine_info_message_bytes,
                           config.handshake_timeout,
                           config.handshake_timeout, config.write_timeout}};
    auto challenge = stream.receive();
    if (!challenge) {
        return Result::failure(transport_error(challenge.error()));
    }
    std::array<std::byte, nonce_bytes> nonce{};
    if (!parse_challenge(challenge.value(), nonce)) {
        return Result::failure(
            {ClusterLifecycleClientErrorCode::Protocol, {}});
    }
    static std::atomic_uint64_t request_sequence{1U};
    const core::u64 request_id =
        request_sequence.fetch_add(1U, std::memory_order_relaxed);
    const auto request = machine_info_request_packet(
        config.shared_secret, node_index, request_id, nonce);
    auto sent = stream.send(request);
    if (!sent) {
        return Result::failure(transport_error(sent.error()));
    }
    auto response = stream.receive();
    if (!response) {
        return Result::failure(transport_error(response.error()));
    }
    ClusterMachineInfo info{};
    switch (parse_machine_info_response(response.value(), config.shared_secret,
                                        request_id, nonce, info)) {
    case ResponseParse::Ok:
        return Result::success(std::move(info));
    case ResponseParse::Authentication:
        return Result::failure(
            {ClusterLifecycleClientErrorCode::AuthenticationFailed, {}});
    case ResponseParse::Protocol:
        return Result::failure(
            {ClusterLifecycleClientErrorCode::Protocol, {}});
    }
    return Result::failure(
        {ClusterLifecycleClientErrorCode::Protocol, {}});
}

core::Result<ClusterSyncStatus, ClusterLifecycleClientError>
request_cluster_sync_status(const asio::ip::tcp::endpoint& endpoint,
                            core::u32 node_index,
                            const ClusterLifecycleClientConfig& config) {
    using Result = core::Result<ClusterSyncStatus, ClusterLifecycleClientError>;
    const auto zero = std::chrono::milliseconds::zero();
    if (!valid_lifecycle_target(endpoint) ||
        !valid_secret(config.shared_secret) || config.connect_timeout <= zero ||
        config.handshake_timeout <= zero || config.write_timeout <= zero) {
        return Result::failure(
            {ClusterLifecycleClientErrorCode::InvalidConfiguration, {}});
    }

    asio::io_context context;
    auto connected =
        connect_with_timeout(endpoint, config.connect_timeout, context);
    if (!connected) {
        return Result::failure(connected.error());
    }
    TcpFramedStream stream{
        std::move(connected).value(),
        FramedStreamLimits{max_cluster_sync_status_message_bytes,
                           config.handshake_timeout,
                           config.handshake_timeout, config.write_timeout}};
    auto challenge = stream.receive();
    if (!challenge) {
        return Result::failure(transport_error(challenge.error()));
    }
    std::array<std::byte, nonce_bytes> nonce{};
    if (!parse_challenge(challenge.value(), nonce)) {
        return Result::failure(
            {ClusterLifecycleClientErrorCode::Protocol, {}});
    }
    static std::atomic_uint64_t request_sequence{1U};
    const core::u64 request_id =
        request_sequence.fetch_add(1U, std::memory_order_relaxed);
    const auto request = sync_status_request_packet(
        config.shared_secret, node_index, request_id, nonce);
    auto sent = stream.send(request);
    if (!sent) {
        return Result::failure(transport_error(sent.error()));
    }
    auto response = stream.receive();
    if (!response) {
        return Result::failure(transport_error(response.error()));
    }
    ClusterSyncStatus status{};
    switch (parse_sync_status_response(response.value(), config.shared_secret,
                                       request_id, nonce, status)) {
    case ResponseParse::Ok:
        return Result::success(std::move(status));
    case ResponseParse::Authentication:
        return Result::failure(
            {ClusterLifecycleClientErrorCode::AuthenticationFailed, {}});
    case ResponseParse::Protocol:
        return Result::failure(
            {ClusterLifecycleClientErrorCode::Protocol, {}});
    }
    return Result::failure(
        {ClusterLifecycleClientErrorCode::Protocol, {}});
}

core::Result<ClusterNodeLog, ClusterLifecycleClientError>
request_cluster_node_log(const asio::ip::tcp::endpoint& endpoint,
                         core::u32 node_index, std::size_t max_lines,
                         const ClusterLifecycleClientConfig& config) {
    using Result = core::Result<ClusterNodeLog, ClusterLifecycleClientError>;
    const auto zero = std::chrono::milliseconds::zero();
    if (!valid_lifecycle_target(endpoint) ||
        !valid_secret(config.shared_secret) || config.connect_timeout <= zero ||
        config.handshake_timeout <= zero || config.write_timeout <= zero) {
        return Result::failure(
            {ClusterLifecycleClientErrorCode::InvalidConfiguration, {}});
    }
    const auto lines = static_cast<std::uint16_t>(std::clamp(
        max_lines, std::size_t{1U}, max_cluster_node_log_lines));

    asio::io_context context;
    auto connected =
        connect_with_timeout(endpoint, config.connect_timeout, context);
    if (!connected) {
        return Result::failure(connected.error());
    }
    TcpFramedStream stream{
        std::move(connected).value(),
        FramedStreamLimits{max_cluster_node_log_message_bytes,
                           config.handshake_timeout,
                           config.handshake_timeout, config.write_timeout}};
    auto challenge = stream.receive();
    if (!challenge) {
        return Result::failure(transport_error(challenge.error()));
    }
    std::array<std::byte, nonce_bytes> nonce{};
    if (!parse_challenge(challenge.value(), nonce)) {
        return Result::failure(
            {ClusterLifecycleClientErrorCode::Protocol, {}});
    }
    static std::atomic_uint64_t request_sequence{1U};
    const core::u64 request_id =
        request_sequence.fetch_add(1U, std::memory_order_relaxed);
    auto sent = stream.send(node_log_request_packet(
        config.shared_secret, node_index, lines, request_id, nonce));
    if (!sent) {
        return Result::failure(transport_error(sent.error()));
    }
    auto response = stream.receive();
    if (!response) {
        return Result::failure(transport_error(response.error()));
    }
    ClusterNodeLog log{};
    switch (parse_node_log_response(response.value(), config.shared_secret,
                                    request_id, nonce, log)) {
    case ResponseParse::Ok:
        return Result::success(std::move(log));
    case ResponseParse::Authentication:
        return Result::failure(
            {ClusterLifecycleClientErrorCode::AuthenticationFailed, {}});
    case ResponseParse::Protocol:
        return Result::failure(
            {ClusterLifecycleClientErrorCode::Protocol, {}});
    }
    return Result::failure({ClusterLifecycleClientErrorCode::Protocol, {}});
}

core::Result<ClusterAssetReadinessReply, ClusterLifecycleClientError>
request_cluster_asset_readiness(
    const asio::ip::tcp::endpoint& endpoint,
    core::u32 node_index,
    std::span<const ClusterAssetRequirement> requirements,
    const ClusterLifecycleClientConfig& config,
    std::stop_token stop) {
    using Result = core::Result<ClusterAssetReadinessReply,
                                ClusterLifecycleClientError>;
    const auto zero = std::chrono::milliseconds::zero();
    if (!valid_lifecycle_target(endpoint) ||
        !valid_secret(config.shared_secret) || config.connect_timeout <= zero ||
        config.handshake_timeout <= zero || config.write_timeout <= zero ||
        config.asset_readiness_timeout <= zero ||
        config.asset_readiness_timeout >
            max_cluster_asset_readiness_timeout ||
        !valid_asset_requirements(requirements)) {
        return Result::failure(
            {ClusterLifecycleClientErrorCode::InvalidConfiguration, {}});
    }
    if (stop.stop_requested()) {
        return Result::failure(
            {ClusterLifecycleClientErrorCode::Cancelled, {}});
    }

    asio::io_context context;
    auto connected =
        connect_with_timeout(endpoint, config.connect_timeout, context, stop);
    if (!connected) {
        return Result::failure(connected.error());
    }
    TcpFramedStream stream{
        std::move(connected).value(),
        FramedStreamLimits{max_cluster_asset_readiness_message_bytes,
                           config.handshake_timeout,
                           config.asset_readiness_timeout,
                           config.write_timeout}};
    std::stop_callback cancel_io{stop, [&stream] { stream.close(); }};
    auto challenge = stream.receive();
    if (!challenge) {
        if (stop.stop_requested()) {
            return Result::failure(
                {ClusterLifecycleClientErrorCode::Cancelled, {}});
        }
        return Result::failure(transport_error(challenge.error()));
    }
    if (stop.stop_requested()) {
        return Result::failure(
            {ClusterLifecycleClientErrorCode::Cancelled, {}});
    }
    std::array<std::byte, nonce_bytes> nonce{};
    if (!parse_challenge(challenge.value(), nonce)) {
        return Result::failure(
            {ClusterLifecycleClientErrorCode::Protocol, {}});
    }
    static std::atomic_uint64_t request_sequence{1U};
    const core::u64 request_id =
        request_sequence.fetch_add(1U, std::memory_order_relaxed);
    const auto request = asset_readiness_request_packet(
        config.shared_secret, node_index, request_id, requirements, nonce);
    auto sent = stream.send(request);
    if (!sent) {
        if (stop.stop_requested()) {
            return Result::failure(
                {ClusterLifecycleClientErrorCode::Cancelled, {}});
        }
        return Result::failure(transport_error(sent.error()));
    }
    auto response = stream.receive();
    if (!response) {
        if (stop.stop_requested()) {
            return Result::failure(
                {ClusterLifecycleClientErrorCode::Cancelled, {}});
        }
        return Result::failure(transport_error(response.error()));
    }
    if (stop.stop_requested()) {
        return Result::failure(
            {ClusterLifecycleClientErrorCode::Cancelled, {}});
    }
    ClusterAssetReadinessReply reply{};
    switch (parse_asset_readiness_response(
        response.value(), config.shared_secret, request_id, requirements,
        nonce, reply)) {
    case ResponseParse::Ok:
        return Result::success(std::move(reply));
    case ResponseParse::Authentication:
        return Result::failure(
            {ClusterLifecycleClientErrorCode::AuthenticationFailed, {}});
    case ResponseParse::Protocol:
        return Result::failure(
            {ClusterLifecycleClientErrorCode::Protocol, {}});
    }
    return Result::failure(
        {ClusterLifecycleClientErrorCode::Protocol, {}});
}

core::Result<ClusterAssetReadinessReply, ClusterLifecycleClientError>
request_cluster_asset_readiness(
    const asio::ip::tcp::endpoint& endpoint,
    core::u32 node_index,
    std::span<const std::string> sources,
    const ClusterLifecycleClientConfig& config,
    std::stop_token stop) {
    using Result = core::Result<ClusterAssetReadinessReply,
                                ClusterLifecycleClientError>;
    try {
        std::vector<ClusterAssetRequirement> requirements;
        requirements.reserve(sources.size());
        for (const std::string& source : sources) {
            requirements.push_back(ClusterAssetRequirement{source});
        }
        return request_cluster_asset_readiness(endpoint, node_index,
                                               requirements, config, stop);
    } catch (...) {
        return Result::failure(
            {ClusterLifecycleClientErrorCode::AllocationFailed, {}});
    }
}

} // namespace mediaserver::net
