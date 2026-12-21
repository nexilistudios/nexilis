/* Copyright (C) 2026 Valtteri Viirret
   This file is part of the Nexilis Project.

   This file is free software: you can redistribute it and/or modify
   it under the terms of the GNU Lesser General Public License as
   published by the Free Software Foundation, either version 3 of the
   License, or (at your option) any later version.

   This file is distributed in the hope that it will be useful,
   but WITHOUT ANY WARRANTY; without even the implied warranty of
   MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
   GNU Lesser General Public License for more details.

   You should have received a copy of the GNU Lesser General Public License
   along with this file.  If not, see <https://gnu.org>. */

#ifndef NEXILIS_SERVER_USER_HH
#define NEXILIS_SERVER_USER_HH

#include <algorithm>
#include <array>
#include <atomic>
#include <bitset>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <nexilis/base_client.hh>
#include <nexilis/nexilis_constants.hh>
#include <nexilis/object/object_2d.hh>
#include <nexilis/util.hh>
#include <optional>
#include <stdexcept>

namespace nexilis::server
{

/// Internal client abstraction for server.
class User : public BaseClient
{
public:
    /// Constructor.
    User(uint64_t id, std::string ip_address, std::string accountId = {},
         bool priorityAdmission = false);

    /// Move constructor.
    User(User&& other) noexcept;

    /// Move assignment operator.
    User& operator=(User&& other) noexcept;

    /// Deleted copy constructor.
    User(const User& other) = delete;

    /// Deleted copy assignment operator.
    User& operator=(const User& other) = delete;

    /// Operator overload for comparison operator.
    bool operator==(const User& other) const
    {
        return getId() == other.getId();
    }

    /// Getter for the ip address.
    /// \return The ip address of the connection.
    const std::string& getIPAddress() const
    {
        return m_ip_address;
    }

    /// Stable application-validated account identity; empty for legacy users.
    const std::string& getAccountId() const
    {
        return m_accountId;
    }

    /// Admission classification fixed when the session is created.
    bool isPriorityAdmission() const
    {
        return m_priorityAdmission;
    }

    /// Random per-session capability used to authenticate UDP datagrams.
    const std::string& getUdpToken() const
    {
        return m_udpToken;
    }

    /// The UDP capability is disclosed only by the initial ID response.
    bool claimInitialUdpToken()
    {
        bool expected = false;
        return m_udpTokenSent.compare_exchange_strong(expected, true);
    }

    uint64_t nextUdpResponseId()
    {
        return m_nextUdpResponseId.fetch_add(1);
    }

    /// Accept a fresh request ID in the bounded, out-of-order replay window.
    bool acceptMessageId(uint64_t id);

    void setRootAccess(bool hasAccess)
    {
        m_hasRootAccess.store(hasAccess);
    }

    bool hasRootAccess() const
    {
        return m_hasRootAccess.load();
    }

    /// Access redeemed by the passphrase.
    void setCommonAccess(bool hasAccess)
    {
        m_hasCommonAccess.store(hasAccess);
    }

    /// Passphrase has been initialized correctly for server.
    bool hasCommonAccess() const
    {
        return m_hasCommonAccess.load();
    }

    void setId(uint64_t id)
    {
        if (!hasRootAccess())
            throw std::logic_error("Root access required to change user ID");
        BaseClient::setId(id);
    }

    void setRoomId(uint64_t roomId)
    {
        if (m_roomId.exchange(roomId) != roomId)
            resetPositionBudget();
    }

    uint64_t getRoomId() const
    {
        return m_roomId.load();
    }

    std::mutex& roomTransitionMutex() const
    {
        return m_roomTransitionMutex;
    }

    /// Transports that can keep one logical user connected.
    enum class Transport : std::uint8_t
    {
        boostTcp,
        boostUdp,
        unixStream,
        unixDgram,
        inetTcp,
        inetUdp,
    };

    static constexpr std::size_t transportCount = 6;

    /// Presence after a transport ends. The snapshot is taken while the
    /// transport state is locked so concurrent endings cannot both decide that
    /// they closed the last transport.
    struct TransportStatus
    {
        bool anyActive = false;
        bool transportActive = false;
    };

    /// Register one stream connection for a transport.
    void registerStreamTransport(Transport transport);

    /// End one stream connection and return the remaining presence.
    TransportStatus endStreamTransport(Transport transport);

    /// Record datagram activity, activating the transport if needed.
    void touchDatagramTransport(Transport transport,
                                std::chrono::steady_clock::time_point now);

    /// End an active datagram transport and return the remaining presence.
    TransportStatus endDatagramTransport(Transport transport);

    /// Activate pending-handshake presence. Multiple handshakes on one user
    /// are counted so a failed attempt cannot cancel another one.
    void beginPendingHandshake(std::chrono::steady_clock::time_point now);

    /// One-time secret sent only in the initial Boost TCP port response.
    std::string getBoostTcpSwitchToken() const;

    /// Claim the pending Boost TCP switch with its separate one-time secret.
    bool claimPendingBoostTcpSession(const std::string& address, const std::string& token);

    /// End one pending handshake and return the remaining presence.
    TransportStatus endPendingHandshake();

    /// Atomically claim idle pending handshakes for cleanup.
    std::optional<TransportStatus> expirePendingHandshakes(
            std::chrono::steady_clock::time_point now,
            std::chrono::milliseconds timeout);

    /// Atomically cancel every pending handshake for cleanup.
    std::optional<TransportStatus> cancelPendingHandshakes();

    /// Atomically claim an idle datagram transport for cleanup.
    std::optional<TransportStatus> expireDatagramTransport(
            Transport transport,
            std::chrono::steady_clock::time_point now,
            std::chrono::milliseconds timeout);

    /// Whether any transport or pending handshake keeps this user alive.
    bool hasTransportPresence() const;

    /// Whether the given transport is currently active.
    bool hasTransport(Transport transport) const;

    /// Clear the send callback associated with a closed transport.
    void clearSendCallback(Transport transport);

    /// Atomically check and record the last accepted shot across transports.
    bool acceptShot(std::chrono::steady_clock::time_point now,
                    std::chrono::duration<float> interval)
    {
        std::lock_guard<std::mutex> lock(m_shotMutex);
        if (now - m_lastShotTime < interval)
            return false;
        m_lastShotTime = now;
        return true;
    }

    /// Atomically check and record the last accepted broadcast across transports.
    bool acceptBroadcast(std::chrono::steady_clock::time_point now,
                         std::chrono::duration<float> interval)
    {
        std::lock_guard<std::mutex> lock(m_broadcastMutex);
        if (now - m_lastBroadcastTime < interval)
            return false;
        m_lastBroadcastTime = now;
        return true;
    }

    /// Atomically check and consume one command from a token bucket.
    /// \param now Current steady-clock time.
    /// \param ratePerSecond Sustained commands per second. Values below
    ///        `NEXILIS_MIN_MAX_COMMAND_RATE`, including non-finite values,
    ///        are raised to the minimum so the limit cannot be disabled.
    /// \param burstCapacity Maximum tokens the bucket may hold. Values below
    ///        one are raised to one so a single command is always possible.
    /// \return True when the command may be dispatched.
    bool acceptCommand(std::chrono::steady_clock::time_point now,
                       float ratePerSecond,
                       float burstCapacity);

    /// Reserve client-reported movement time across 2D, 3D, and transports.
    /// At most 0.25 seconds may be banked; the budget refills in real time.
    bool acceptMovementDuration(std::chrono::steady_clock::time_point now,
                                float durationSeconds);

    /// Atomically check and record a client-declared position update. The
    /// first accepted update after joining or spawning is treated as initial
    /// placement and is not distance-limited; the application handler must
    /// still approve it. Later updates may travel at most `maxSpeed` units
    /// per second, plus a small tolerance for clock and floating-point error.
    /// The distance must be measured from the server's current position.
    bool acceptPositionUpdate(std::chrono::steady_clock::time_point now,
                              double distance, float maxSpeed)
    {
        constexpr double tolerance = 0.05;
        std::lock_guard lock(m_positionMutex);
        if (!m_positionBudgetInitialized)
        {
            m_positionBudgetInitialized = true;
            m_lastPositionUpdate = now;
            return true;
        }
        const std::chrono::duration<float> elapsed = now - m_lastPositionUpdate;
        const double allowed = std::max(0.0, static_cast<double>(maxSpeed) * elapsed.count()) +
                               tolerance;
        if (distance > allowed)
            return false;
        m_lastPositionUpdate = now;
        return true;
    }

    /// Permit the next direct position request to place the player, for
    /// example after a server-controlled respawn.
    void resetPositionBudget()
    {
        std::lock_guard lock(m_positionMutex);
        m_positionBudgetInitialized = false;
        m_lastPositionUpdate = {};
    }

    void setUsername(const std::string& username)
    {
        BaseClient::setBaseUsername(username);
    }

    /// Protocol specific stuff.

    /// \defgroup UserBoostTCP Sending messages via Boost TCP.

    /// Is boost TCP send function set?
    /// \ingroup UserBoostTCP
    bool isBoostTCPSet() const
    {
        std::lock_guard<std::mutex> lock(m_sendMutex);
        return m_boostTCPSendToClient != nullptr;
    }

    /// Set the boost TCP send function.
    /// \ingroup UserBoostTCP
    void setBoostTCPSend(const std::function<void(const nx_data&)>& sendFunction)
    {
        std::lock_guard<std::mutex> lock(m_sendMutex);
        m_boostTCPSendToClient = sendFunction;
    }

    /// Send data using boost TCP.
    /// \ingroup UserBoostTCP
    bool boostTCPSend(const nx_data& data);

    ///\defgroup UserBoostUDP Sending messages via Boost UDP

    /// Is boost UDP send function set?
    /// \ingroup UserBoostUDP
    bool isBoostUDPSet() const
    {
        std::lock_guard<std::mutex> lock(m_sendMutex);
        return m_boostUDPSendToClient != nullptr;
    }

    /// Set the boost UDP send function.
    /// \ingroup UserBoostUDP
    void setBoostUDPSend(const std::function<void(const nx_data&)>& sendFunction)
    {
        std::lock_guard<std::mutex> lock(m_sendMutex);
        m_boostUDPSendToClient = sendFunction;
    }

    /// Send data using boost UDP.
    /// \ingroup UserBoostUDP
    bool boostUDPSend(const nx_data& data);

    /// \defgroup UserUnixStream Send data using unix stream soccets.

    /// Is User unixstream send function set?
    /// \ingroup UserUnixStream
    bool isUnixStreamSet() const
    {
        std::lock_guard<std::mutex> lock(m_sendMutex);
        return m_unixStreamSendToClient != nullptr;
    }

    /// \ingroup UserUnixStream
    void setUnixStreamSend(const std::function<void(const nx_data&)>& sendFunction)
    {
        std::lock_guard<std::mutex> lock(m_sendMutex);
        m_unixStreamSendToClient = sendFunction;
    }

    /// \ingroup UserUnixStream
    bool unixStreamSend(const nx_data& data);

    /// \defgroup UserUnixDgram Send data using unix dgram sockets.

    /// Is the user unix dgram send function set?
    /// \ingroup UserUnixDgram
    bool isUnixDgramSet() const
    {
        std::lock_guard<std::mutex> lock(m_sendMutex);
        return m_unixDgramSendToClient != nullptr;
    }

    /// Set the unix dgram send function.
    /// \ingroup UserUnixDgram
    void setUnixDgramSend(const std::function<void(const nx_data&)>& sendFunction)
    {
        std::lock_guard<std::mutex> lock(m_sendMutex);
        m_unixDgramSendToClient = sendFunction;
    }

    /// Send data using unix dgram.
    /// \ingroup UserUnixDgram
    bool unixDgramSend(const nx_data& data);

    /// \defgroup UserInetTCP Send data using af_inet TCP sockets.

    /// Is the user af_inet TCP send function set?
    /// \ingroup UserInetTCP
    bool isInetTCPSet() const
    {
        std::lock_guard<std::mutex> lock(m_sendMutex);
        return m_inetTCPSendToClient != nullptr;
    }

    /// Set the af_inet TCP send function.
    /// \ingroup UserInetTCP
    void setInetTCPSend(const std::function<void(const nx_data&)>& sendFunction)
    {
        std::lock_guard<std::mutex> lock(m_sendMutex);
        m_inetTCPSendToClient = sendFunction;
    }

    /// Send data using af_inet TCP.
    /// \ingroup UserInetTCP
    bool inetTCPSend(const nx_data& data);

    /// \defgroup UserInetUDP Send data using af_inet UDP sockets.

    /// Is the user af_inet UDP send function set?
    /// \ingroup UserInetUDP
    bool isInetUDPSet() const
    {
        std::lock_guard<std::mutex> lock(m_sendMutex);
        return m_inetUDPSendToClient != nullptr;
    }

    /// Set the af_inet UDP send function.
    /// \ingroup UserInetUDP
    void setInetUDPSend(const std::function<void(const nx_data&)>& sendFunction)
    {
        std::lock_guard<std::mutex> lock(m_sendMutex);
        m_inetUDPSendToClient = sendFunction;
    }

    /// Send data using af_inet UDP.
    /// \ingroup UserInetUDP
    bool inetUDPSend(const nx_data& data);

private:
    struct ReplayWindow
    {
        std::mutex mutex;
        uint64_t highest = 0;
        std::bitset<1024> seen;
    };

    // General
    std::string m_ip_address;
    std::string m_accountId;
    bool m_priorityAdmission = false;
    std::string m_udpToken;
    std::atomic<bool> m_udpTokenSent{false};
    std::atomic<uint64_t> m_nextUdpResponseId{1};
    std::shared_ptr<ReplayWindow> m_replayWindow = std::make_shared<ReplayWindow>();
    std::atomic<uint64_t> m_roomId{0};
    mutable std::mutex m_roomTransitionMutex;
    mutable std::mutex m_shotMutex;
    std::chrono::steady_clock::time_point m_lastShotTime{};
    mutable std::mutex m_broadcastMutex;
    std::chrono::steady_clock::time_point m_lastBroadcastTime{};
    mutable std::mutex m_commandMutex;
    bool m_commandLimiterInitialized = false;
    std::chrono::steady_clock::time_point m_commandLastRefill{};
    double m_commandTokens = 0.0;
    mutable std::mutex m_movementMutex;
    bool m_movementBudgetInitialized = false;
    std::chrono::steady_clock::time_point m_movementLastRefill{};
    double m_movementSeconds = 0.0;
    mutable std::mutex m_positionMutex;
    bool m_positionBudgetInitialized = false;
    std::chrono::steady_clock::time_point m_lastPositionUpdate{};

    // Transport presence. A user stays registered while any stream connection,
    // datagram transport, or pending handshake remains.
    mutable std::mutex m_transportMutex;
    std::array<std::size_t, transportCount> m_streamTransportConnections{};
    std::array<bool, transportCount> m_datagramTransportActive{};
    std::array<std::chrono::steady_clock::time_point, transportCount>
            m_datagramLastActivity{};
    std::size_t m_pendingHandshakes = 0;
    std::chrono::steady_clock::time_point m_pendingHandshakeSince{};
    std::string m_boostTcpSwitchToken;

private:
    mutable std::mutex m_sendMutex;
    std::function<void(nx_data)> m_boostTCPSendToClient = nullptr;
    std::function<void(nx_data)> m_boostUDPSendToClient = nullptr;
    std::function<void(nx_data)> m_unixStreamSendToClient = nullptr;
    std::function<void(nx_data)> m_unixDgramSendToClient = nullptr;
    std::function<void(nx_data)> m_inetTCPSendToClient = nullptr;
    std::function<void(nx_data)> m_inetUDPSendToClient = nullptr;

private:
    /// Access area.
    std::atomic<bool> m_hasRootAccess{false};
    std::atomic<bool> m_hasCommonAccess{false};
};

} // namespace nexilis::server

#endif
