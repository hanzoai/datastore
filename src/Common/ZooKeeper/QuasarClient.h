#pragma once

#include "config.h"

#include <Common/Crypto/PurePQTLS.h>
#include <Common/ZooKeeper/IKeeper.h>
#include <Common/ZooKeeper/KeeperFeatureFlags.h>
#include <Common/ZooKeeper/QuasarWire.h>
#include <Common/ZooKeeper/ShuffleHost.h>
#include <Common/ZooKeeper/ZooKeeperArgs.h>
#include <base/types.h>

#if USE_SILK
#    include <silk/fibers/event.h>
#endif

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <thread>
#include <unordered_map>
#include <vector>

namespace Coordination
{

/// Native C++ Pure-PQ ZAP Coordination client implementing Coordination::IKeeper directly
/// against a Hanzo Quasar cluster (hanzoai/ha/quasar) with ZERO legacy ZooKeeper :9181 Jute
/// wire framing.
///
/// Transport & Consensus guarantees:
/// - Single persistent, multiplexed, pipelined Pure-PQ mTLS 1.3 connection (ML-KEM-1024 +
///   FIPS 204 ML-DSA-65 via OpenSSL 3.5+); fails closed on P-256 / classical downgrades.
/// - Native Quasar ZAP opcodes matching hanzoai/ha/quasar/client_zap.go (commit 55dbf8088):
///     * 0x39 ApplyBatch (1-RTT pipelined atomic writes & Multi transactions)
///     * 0x3A ReadLinearizable (1-RTT linearizable ReadIndex reads)
///     * 0x3B WatchSubscribe + 0x3C WatchEvent (multiplexed push watch stream)
///     * 0x3D ApplyReply (async pipelined finality reply correlated by uint64 req_id)
/// - Cryptographic verification of StateHash monotonicity and QuasarCert FIPS 204 ML-DSA-65
///   validator quorum signatures on every finalized commit.
class QuasarClient final : public IKeeper
{
public:
    QuasarClient(
        const zkutil::ShuffleHosts & nodes,
        const zkutil::ZooKeeperArgs & args_);

    ~QuasarClient() override;

    QuasarClient(const QuasarClient &) = delete;
    QuasarClient & operator=(const QuasarClient &) = delete;

    // --- Coordination::IKeeper interface ---

    bool isExpired() const override { return expired.load(std::memory_order_acquire); }
    silk::FiberEvent & getExpiredEvent() override;

    std::optional<int8_t> getConnectedNodeIdx() const override;
    String getConnectedHostPort() const override;
    int64_t getConnectionXid() const override { return next_xid.load(std::memory_order_relaxed); }
    int64_t getSessionID() const override { return session_id.load(std::memory_order_acquire); }
    int64_t getLastZXIDSeen() const override { return last_zxid_seen.load(std::memory_order_acquire); }
    Int64 getLastReceivedTimestamp() const override { return last_received_us.load(std::memory_order_relaxed); }

    bool isFeatureEnabled(DB::KeeperFeatureFlag flag) const override { return keeper_feature_flags.isEnabled(flag); }
    const DB::KeeperFeatureFlags * getKeeperFeatureFlags() const override { return &keeper_feature_flags; }

    void create(
        const String & path,
        const String & data,
        bool is_ephemeral,
        bool is_sequential,
        const ACLs & acls,
        CreateCallback callback) override;

    void remove(
        const String & path,
        int32_t version,
        RemoveCallback callback) override;

    void removeRecursive(
        const String & path,
        uint32_t remove_nodes_limit,
        RemoveRecursiveCallback callback) override;

    void listRecursive(
        const String & path,
        uint32_t get_children_recursive_nodes_limit,
        ListRecursiveCallback callback) override;

    void listWithOptions(
        const String & path,
        const ListOptions & options,
        ListWithOptionsCallback callback,
        WatchCallbackPtrOrEventPtr watch) override;

    void exists(
        const String & path,
        ExistsCallback callback,
        WatchCallbackPtrOrEventPtr watch) override;

    void get(
        const String & path,
        GetCallback callback,
        WatchCallbackPtrOrEventPtr watch) override;

    void set(
        const String & path,
        const String & data,
        int32_t version,
        SetCallback callback) override;

    void list(
        const String & path,
        ListRequestType list_request_type,
        ListCallback callback,
        WatchCallbackPtrOrEventPtr watch,
        bool with_stat,
        bool with_data) override;

    void check(
        const String & path,
        int32_t version,
        CheckCallback callback) override;

    void sync(
        const String & path,
        SyncCallback callback) override;

    void reconfig(
        std::string_view joining,
        std::string_view leaving,
        std::string_view new_members,
        int32_t version,
        ReconfigCallback callback) override;

    void multi(
        std::span<const RequestPtr> requests,
        MultiCallback callback) override;

    void multi(
        const Requests & requests,
        MultiCallback callback) override;

    void getACL(const String & path, GetACLCallback callback) override;

    void finalize(const String & reason) override;

    // --- Quasar cryptographic & observability accessors ---

    uint64_t getLastEpoch() const { return last_epoch.load(std::memory_order_acquire); }
    uint64_t getLastHeight() const { return last_height.load(std::memory_order_acquire); }
    Hash32 getLastStateHash() const;
    std::optional<QuasarCert> getLastVerifiedCert() const;
    std::optional<DB::PurePQHandshakeInfo> getNegotiatedTLSInfo() const;
    String getConnectedPeerID() const;

    /// Direct batch submission over 0x39 ApplyBatch (useful for tests & low-level callers).
    void submitRawBatch(
        std::vector<std::vector<uint8_t>> payloads,
        std::function<void(const QuasarApplyResponse &)> callback);

private:
    struct PendingCall
    {
        uint16_t op = 0;
        uint64_t apply_req_id = 0;
        std::function<void(Error, std::vector<uint8_t>)> on_read_done;
        std::function<void(const QuasarFinalizedAck &)> on_ack;
    };

    struct PendingApply
    {
        std::function<void(const QuasarApplyResponse &)> on_reply;
    };

    void connectToAnyNode(const zkutil::ShuffleHosts & nodes);
    void connectToHost(const String & host_port, int8_t original_index);
    void bootstrapSessionAndWatches();

    void ioThreadLoop();
    void callbackThreadLoop();
    void handleIncomingFrame(std::span<const uint8_t> frame);
    void handleWatchPush(const QuasarWatchEvent & ev);
    bool verifyAndTrackState(uint64_t epoch, uint64_t height, const Hash32 & state_hash, const std::optional<QuasarCert> & cert, String & err_out);

    void enqueueOutgoingFrame(std::vector<uint8_t> frame);
    void enqueueCallback(std::function<void()> fn);
    void wakeIOThread();

    void sendWriteRequest(QuasarKeeperReq req, std::function<void(Error, const QuasarKeeperResp &)> cb);
    void sendReadRequest(
        QuasarKeeperReq req,
        std::function<void(Error, const QuasarKeeperResp &)> cb,
        WatchCallbackPtrOrEventPtr watch = {},
        bool is_list_watch = false);

    void registerWatch(const String & full_path, WatchCallbackPtrOrEventPtr watch, bool is_list_watch);
    String applyChroot(const String & path) const;
    String stripChroot(const String & path) const;
    void failAllPendingAndWatches(const String & reason);
    void closeTransportLocked();

    zkutil::ZooKeeperArgs args;
    DB::KeeperFeatureFlags keeper_feature_flags;

    std::atomic<bool> expired{false};
    std::atomic<bool> stopping{false};
    std::atomic<int64_t> session_id{0};
    std::atomic<int64_t> next_xid{1};
    std::atomic<int64_t> last_zxid_seen{0};
    std::atomic<Int64> last_received_us{0};
    std::atomic<uint64_t> next_apply_req_id{1};
    std::atomic<uint32_t> next_corr_id{1};
    std::atomic<uint64_t> last_epoch{0};
    std::atomic<uint64_t> last_height{0};

    mutable std::mutex state_mu;
    std::optional<int8_t> connected_node_idx;
    String connected_host_port;
    String connected_peer_id;
    Hash32 last_state_hash{};
    bool has_state_hash = false;
    std::optional<QuasarCert> last_verified_cert;
    std::optional<DB::PurePQHandshakeInfo> tls_info;

    /// Socket + OpenSSL 3.5+ Pure-PQ TLS state (owned exclusively by io_thread once started).
    int sock_fd = -1;
    int wakeup_pipe[2]{-1, -1};
#if USE_SSL
    DB::SSLContextPtr ssl_ctx;
    DB::SSLPtr ssl;
#endif

    /// Outgoing frame queue -> io_thread.
    std::mutex send_mu;
    std::deque<std::vector<uint8_t>> send_queue;

    /// In-flight correlation maps.
    std::mutex pending_mu;
    std::unordered_map<uint32_t, PendingCall> pending_calls;
    std::unordered_map<uint64_t, PendingApply> pending_applies;

    /// Registered local watches fired on 0x3C WatchEvent push.
    std::mutex watch_registry_mu;
    Watches data_watches;
    Watches list_watches;

    /// Serialized callback delivery thread (matching IKeeper sequential callback contract).
    std::mutex cb_mu;
    std::condition_variable cb_cv;
    std::deque<std::function<void()>> cb_queue;
    bool cb_stop = false;

    std::thread io_thread;
    std::thread callback_thread;

#if USE_SILK
    silk::FiberEvent expired_event;
#endif
};

}
