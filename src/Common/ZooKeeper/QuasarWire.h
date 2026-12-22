#pragma once

#include <Common/ZooKeeper/IKeeper.h>
#include <Common/ZooKeeper/ZooKeeperConstants.h>
#include <base/types.h>

#include <array>
#include <cstdint>
#include <map>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace Coordination
{

/// Native pipelined Pure-PQ ZAP wire constants matching hanzoai/ha/quasar/client_zap.go
/// (commit 55dbf8088) and lux.network/zap v1.2.14 framing.
inline constexpr uint16_t ZAP_OP_CLIENT_APPLY_BATCH       = 0x39;
inline constexpr uint16_t ZAP_OP_CLIENT_READ_LINEARIZABLE = 0x3A;
inline constexpr uint16_t ZAP_OP_CLIENT_WATCH_SUBSCRIBE   = 0x3B;
inline constexpr uint16_t ZAP_OP_CLIENT_WATCH_EVENT       = 0x3C;
inline constexpr uint16_t ZAP_OP_CLIENT_APPLY_REPLY       = 0x3D;

inline constexpr uint16_t ZAP_WIRE_VERSION_2       = 2;
inline constexpr size_t   ZAP_HEADER_SIZE          = 16;
inline constexpr size_t   ZAP_MAX_NODE_ID_LEN      = 60;
inline constexpr size_t   ZAP_CORRELATED_HDR_SIZE  = 8;
inline constexpr uint32_t ZAP_REQ_FLAG_REQ         = 1;
inline constexpr uint32_t ZAP_REQ_FLAG_RESP        = 2;
inline constexpr uint32_t ZAP_MAX_FRAME_SIZE       = 64u * 1024u * 1024u;

using Hash32 = std::array<uint8_t, 32>;

/// Dual-layer post-quantum finality certificate matching quasar.QuasarCert
/// (hanzoai/ha/quasar/types.go & quasar/codec.go).
struct QuasarCert
{
    uint32_t chain_id = 0;
    uint64_t epoch = 0;
    uint64_t height = 0;
    Hash32 prev_hash{};
    Hash32 value_hash{};
    std::vector<uint8_t> finality_digest;
    std::vector<uint8_t> aggregate_bls;
    /// Deterministic lexicographically sorted map of validator node_id -> FIPS 204 ML-DSA-65 signature.
    std::map<String, std::vector<uint8_t>> mldsa_sigs;

    bool operator==(const QuasarCert &) const = default;
};

struct QuasarResult
{
    std::vector<uint8_t> data;
    String err;

    bool operator==(const QuasarResult &) const = default;
};

struct QuasarFinalizedAck
{
    bool ok = false;
    uint64_t height = 0;
    String err;

    bool operator==(const QuasarFinalizedAck &) const = default;
};

struct QuasarApplyResponse
{
    uint64_t req_id = 0;
    bool ok = false;
    String err;
    uint64_t epoch = 0;
    uint64_t height = 0;
    Hash32 state_hash{};
    std::vector<QuasarResult> results;
    std::optional<QuasarCert> cert;

    bool operator==(const QuasarApplyResponse &) const = default;
};

struct QuasarReadResponse
{
    bool ok = false;
    String err;
    uint64_t epoch = 0;
    uint64_t height = 0;
    Hash32 state_hash{};
    std::vector<uint8_t> data;

    bool operator==(const QuasarReadResponse &) const = default;
};

struct QuasarWatchEvent
{
    uint64_t epoch = 0;
    uint64_t height = 0;
    Hash32 state_hash{};
    std::vector<uint8_t> payload;

    bool operator==(const QuasarWatchEvent &) const = default;
};

// --- lux.network/zap v1.2.14 binary framing codecs ---

std::vector<uint8_t> encodeZAPNodeIDHandshake(std::string_view node_id);
std::optional<String> decodeZAPNodeIDHandshake(std::span<const uint8_t> raw);

std::vector<uint8_t> encodeZAPRaw(uint16_t op, std::span<const uint8_t> payload);
bool decodeZAPRaw(std::span<const uint8_t> raw, uint16_t & op_out, std::vector<uint8_t> & payload_out);

std::vector<uint8_t> wrapZAPCorrelated(uint32_t corr_id, uint32_t flag, std::span<const uint8_t> zap_msg);
bool unwrapZAPCorrelated(
    std::span<const uint8_t> frame,
    uint32_t & corr_id_out,
    uint32_t & flag_out,
    std::span<const uint8_t> & zap_msg_out);

// --- Quasar client/server binary RPC codecs (1-to-1 with hanzoai/ha/quasar/client_zap.go) ---

std::vector<uint8_t> encodeQuasarApplyReq(
    uint64_t req_id,
    bool include_cert,
    const std::vector<std::vector<uint8_t>> & payloads);

bool decodeQuasarApplyReq(
    std::span<const uint8_t> raw,
    uint64_t & req_id_out,
    bool & include_cert_out,
    std::vector<std::vector<uint8_t>> & payloads_out);

std::vector<uint8_t> encodeQuasarApplyResp(const QuasarApplyResponse & resp);
std::optional<QuasarApplyResponse> decodeQuasarApplyResp(std::span<const uint8_t> raw);

std::vector<uint8_t> encodeQuasarReadResp(const QuasarReadResponse & resp);
std::optional<QuasarReadResponse> decodeQuasarReadResp(std::span<const uint8_t> raw);

std::vector<uint8_t> encodeQuasarFinalizedAck(const QuasarFinalizedAck & ack);
std::optional<QuasarFinalizedAck> decodeQuasarFinalizedAck(std::span<const uint8_t> raw);

std::vector<uint8_t> encodeQuasarWatchEvent(const QuasarWatchEvent & ev);
std::optional<QuasarWatchEvent> decodeQuasarWatchEvent(std::span<const uint8_t> raw);

void appendQuasarCert(std::vector<uint8_t> & dst, const QuasarCert & cert);
std::optional<QuasarCert> decodeQuasarCert(std::span<const uint8_t> raw);

/// Verifies a QuasarCert's epoch/height binding, finality digest, quorum threshold, and
/// (when validator_mldsa_pubkeys is non-empty) FIPS 204 ML-DSA-65 signatures via OpenSSL 3.5+.
bool verifyQuasarCert(
    const QuasarCert & cert,
    uint64_t expected_epoch,
    uint64_t expected_height,
    uint32_t quorum_threshold,
    const std::map<String, std::vector<uint8_t>> & validator_mldsa_pubkeys,
    String & error_out);

// --- quasarkeeper.Mutation / Request / Response JSON codecs (zero ZooKeeper Jute wire) ---

enum class QuasarMutationKind : uint8_t
{
    Request = 1,
    SessionCreate = 2,
    SessionExpire = 3,
};

struct QuasarKeeperReq
{
    int64_t xid = 0;
    OpNum op = OpNum::Error;
    String path;
    String data;
    ACLs acls;
    int32_t flags = 0;
    int32_t version = -1;
    bool watch = false;
    uint8_t list_filter = 0;
    bool with_stat = false;
    bool with_data = false;
    uint32_t remove_limit = 0;
    std::optional<Stat> stat_to_check;
    std::vector<QuasarKeeperReq> sub_requests;
};

struct QuasarKeeperResp
{
    int64_t xid = 0;
    int64_t zxid = 0;
    Error err = Error::ZOK;
    OpNum op = OpNum::Error;
    String path_created;
    String data;
    Stat stat{};
    std::vector<String> children;
    std::vector<Stat> child_stats;
    std::vector<String> child_data;
    ACLs acls;
    String sync_path;
    std::vector<QuasarKeeperResp> sub_resps;
    bool multi_failed = false;
};

std::vector<uint8_t> encodeQuasarSessionCreateMutation(
    int64_t session_id,
    int32_t timeout_ms,
    const std::array<uint8_t, PASSWORD_LENGTH> & password);

std::vector<uint8_t> encodeQuasarRequestMutation(int64_t session_id, const QuasarKeeperReq & req);
std::vector<uint8_t> encodeQuasarReadQuery(const QuasarKeeperReq & req);
std::vector<uint8_t> encodeQuasarKeeperResponse(const QuasarKeeperResp & resp);
std::optional<QuasarKeeperResp> decodeQuasarKeeperResponse(std::span<const uint8_t> raw);

/// Extracts `(path, Event)` notifications implied by a committed Mutation JSON watch payload.
std::vector<std::pair<String, Event>> extractWatchTriggersFromMutationPayload(std::span<const uint8_t> payload);

/// Base64 and hex helpers used by QuasarWire & QuasarClient config parsing.
String base64Encode(std::span<const uint8_t> input);
std::optional<std::vector<uint8_t>> base64Decode(std::string_view input);
std::optional<std::vector<uint8_t>> hexDecode(std::string_view hex);

}
