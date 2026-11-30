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

#ifndef NEXILIS_CLIENT_API_HH
#define NEXILIS_CLIENT_API_HH

#include <nexilis/logger/file_log.hh>
#include <nexilis/logger/log.hh>

#include <nexilis/client/client_config.hh>
#include <nexilis/client/read_result.hh>
#include <nexilis/client/room.hh>
#include <nexilis/nx_class.hh>

#include <nexilis/json.hh>
#include <nexilis/nexilis_constants.hh>
#include <nexilis/object/game_item.hh>
#include <nexilis/object/object_2d.hh>
#include <nexilis/object/object_3d.hh>
#include <nexilis/types/vector2.hh>
#include <nexilis/types/vector3.hh>

#include <boost/json/object.hpp>

#include <atomic>
#include <bitset>
#include <cassert>
#include <cstdint>
#include <future>
#include <mutex>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace nexilis::client
{

class ClientAPI : public NxClass
{
public:
    class ClientData
    {
    public:
        ClientData() = default;

        ClientData(ClientData&& other)
            : m_clientId(other.m_clientId.load()),
              m_roomId(other.m_roomId.load()),
              m_nextMessageId(other.m_nextMessageId.load()),
              m_udpTokenMutex(),
              m_responseWindow(std::move(other.m_responseWindow))
        {
            std::lock_guard<std::mutex> lock(other.m_udpTokenMutex);
            m_udpToken = std::move(other.m_udpToken);
            m_boostTcpSwitchToken = std::move(other.m_boostTcpSwitchToken);
        }

        ClientData& operator=(ClientData&& other)
        {
            if (this != &other)
            {
                std::scoped_lock lock(m_udpTokenMutex, other.m_udpTokenMutex);
                m_clientId.store(other.m_clientId.load());
                m_roomId.store(other.m_roomId.load());
                m_nextMessageId.store(other.m_nextMessageId.load());
                m_responseWindow = std::move(other.m_responseWindow);
                m_udpToken = std::move(other.m_udpToken);
                m_boostTcpSwitchToken = std::move(other.m_boostTcpSwitchToken);
            }
            return *this;
        }

        ClientData(const ClientData&) = delete;
        ClientData& operator=(const ClientData&) = delete;

        uint64_t getClientId() const
        {
            return m_clientId.load();
        };

        uint64_t getRoomId() const
        {
            return m_roomId.load();
        }

        void setClientId(uint64_t id)
        {
            m_clientId.store(id);
        }

        void setRoomId(uint64_t id)
        {
            m_roomId.store(id);
        }

        uint64_t nextMessageId()
        {
            uint64_t id = m_nextMessageId.load();
            do
            {
                if (id == 0 || id == NEXILIS_MAX)
                    throw std::overflow_error("Client message ID sequence exhausted");
            } while (!m_nextMessageId.compare_exchange_weak(id, id + 2));
            return id;
        }

        std::string getUdpToken() const
        {
            std::lock_guard<std::mutex> lock(m_udpTokenMutex);
            return m_udpToken;
        }

        void setUdpToken(std::string token)
        {
            std::lock_guard<std::mutex> lock(m_udpTokenMutex);
            m_udpToken = std::move(token);
            if (m_responseWindow)
            {
                std::lock_guard replayLock(m_responseWindow->mutex);
                m_responseWindow->highest = 0;
                m_responseWindow->seen.reset();
            }
        }

        void setBoostTcpSwitchToken(std::string token)
        {
            std::lock_guard<std::mutex> lock(m_udpTokenMutex);
            m_boostTcpSwitchToken = std::move(token);
        }

        std::string takeBoostTcpSwitchToken()
        {
            std::lock_guard<std::mutex> lock(m_udpTokenMutex);
            return std::exchange(m_boostTcpSwitchToken, {});
        }

        bool acceptUdpResponseId(uint64_t id)
        {
            if (id == 0 || !m_responseWindow)
                return false;
            std::lock_guard lock(m_responseWindow->mutex);
            auto& window = *m_responseWindow;
            if (id > window.highest)
            {
                const auto delta = id - window.highest;
                if (delta >= window.seen.size())
                    window.seen.reset();
                else
                    window.seen <<= delta;
                window.highest = id;
                window.seen.set(0);
                return true;
            }
            const auto offset = window.highest - id;
            if (offset >= window.seen.size() || window.seen.test(offset))
                return false;
            window.seen.set(offset);
            return true;
        }

    private:
        struct ResponseWindow
        {
            std::mutex mutex;
            uint64_t highest = 0;
            std::bitset<1024> seen;
        };
        std::atomic<uint64_t> m_clientId = 0;
        std::atomic<uint64_t> m_roomId = 0;
        std::atomic<uint64_t> m_nextMessageId = 1;
        mutable std::mutex m_udpTokenMutex;
        std::string m_udpToken;
        std::string m_boostTcpSwitchToken;
        std::shared_ptr<ResponseWindow> m_responseWindow = std::make_shared<ResponseWindow>();
    };

    struct DamageEvent
    {
        uint64_t shooter_id = 0;
        uint64_t target_id = 0;
        float damage = 0.0f;
        float new_health = 0.0f;
    };

    struct RespawnEvent
    {
        uint64_t target_id = 0;
    };

    /// One row of the kill/death leaderboard.
    struct LeaderboardEntry
    {
        uint64_t id = 0;
        std::string username;
        std::string team;
        uint64_t kills = 0;
        uint64_t deaths = 0;
    };

    /// A player stats update pushed to the client by the server (on kill and
    /// on team join). The client merges these entries into its local
    /// kill/death table; it does not request stats on demand.
    struct LeaderboardEvent
    {
        std::vector<LeaderboardEntry> entries;
    };

    /// A positional sound event relayed by the server so clients can
    /// spatialize sounds other players made (e.g. footsteps or gunshots).
    /// `client_id` is the player that triggered the sound.
    struct AudioEvent
    {
        uint64_t client_id = 0;
        /// Sound identifier (client-defined, e.g. footstep or shoot).
        uint8_t sound = 0;
        float x = 0.0f, y = 0.0f, z = 0.0f;
    };

    /// Animation chosen by an application server for a room player.
    struct AnimationEvent
    {
        uint64_t room_id = 0;
        uint64_t client_id = 0;
        std::string state;
        std::string weapon;
        float duration = 0.0f;
    };

    /// Application event emitted by the server, separate from player chat.
    struct ServerRoomEvent
    {
        uint64_t room_id = 0;
        std::string event;
        boost::json::value payload;
    };

    /// Player 2D shoot event.
    struct Player2DShootEvent
    {
        uint64_t shooter_id = 0;
        float direction_x = 0.0f;
        float direction_y = 0.0f;
    };

    /// Base for application-managed match notifications.
    struct MatchEvent
    {
        enum class Kind
        {
            bomb,
            deathmatch
        };
        virtual ~MatchEvent() = default;
        virtual Kind kind() const = 0;
        uint64_t room_id = 0;
    };

    /// Authoritative state of an application-managed bomb round.
    struct BombMatchEvent : MatchEvent
    {
        Kind kind() const override
        {
            return Kind::bomb;
        }
        uint64_t round = 0;
        uint64_t terrorist_score = 0;
        uint64_t counter_terrorist_score = 0;
        uint64_t queue_position = 0;
        std::string phase;
        std::string team;
        std::string notice;
        float seconds = 0.0f;
        float bomb_x = 0.0f, bomb_y = 0.0f, bomb_z = 0.0f;
        bool bomb_planted = false;
        bool active = false;
        bool alive = false;
        /// Player IDs currently alive in this bomb round (authoritative roster).
        std::vector<uint64_t> alive_players;
    };

    /// A deathmatch player entering or leaving the respawn wait.
    struct DeathmatchMatchEvent : MatchEvent
    {
        Kind kind() const override
        {
            return Kind::deathmatch;
        }
        uint64_t player_id = 0;
        bool alive = false;
        float respawn_seconds = 0.0f;
    };

    class ClientAPIData
    {
    public:
        /// Constructor.
        ClientAPIData()
            : m_damageMutex(std::make_unique<std::mutex>()),
              m_roomsMutex(std::make_unique<std::mutex>())
        {
        }

        /// Move constructor.
        ClientAPIData(ClientAPIData&& other)
            : m_isInitialized(other.m_isInitialized.load()),
              m_isOverLappingAllowed2D(std::move(other.m_isOverLappingAllowed2D)),
              m_serverClientCount(other.m_serverClientCount.load()),
              m_currentlyActiveRooms(std::move(other.m_currentlyActiveRooms)),
              m_messageIds(std::move(other.m_messageIds)),
              m_callbacks(std::move(other.m_callbacks)),
              m_pendingDamageEvents(std::move(other.m_pendingDamageEvents)),
              m_pendingRespawnEvents(std::move(other.m_pendingRespawnEvents)),
              m_pendingLeaderboardEvents(std::move(other.m_pendingLeaderboardEvents)),
              m_pendingAudioEvents(std::move(other.m_pendingAudioEvents)),
              m_pendingAnimationEvents(std::move(other.m_pendingAnimationEvents)),
              m_pendingServerRoomEvents(std::move(other.m_pendingServerRoomEvents)),
              m_pendingMatchEvents(std::move(other.m_pendingMatchEvents)),
              m_pendingPlayer2DShootEvents(std::move(other.m_pendingPlayer2DShootEvents)),
              m_damageMutex(std::move(other.m_damageMutex)),
              m_roomsMutex(std::move(other.m_roomsMutex))
        {
            if (!other.m_roomsMutex)
            {
                other.m_roomsMutex = std::make_unique<std::mutex>();
            }
        }

        /// Move assignment operator.
        ClientAPIData& operator=(ClientAPIData&& other)
        {
            if (this != &other)
            {
                m_isInitialized.store(other.m_isInitialized.load());
                m_isOverLappingAllowed2D = std::move(other.m_isOverLappingAllowed2D);
                m_serverClientCount.store(other.m_serverClientCount.load());
                m_currentlyActiveRooms = std::move(other.m_currentlyActiveRooms);
                m_messageIds = std::move(other.m_messageIds);
                m_callbacks = std::move(other.m_callbacks);
                m_pendingDamageEvents = std::move(other.m_pendingDamageEvents);
                m_pendingRespawnEvents = std::move(other.m_pendingRespawnEvents);
                m_pendingLeaderboardEvents = std::move(other.m_pendingLeaderboardEvents);
                m_pendingAudioEvents = std::move(other.m_pendingAudioEvents);
                m_pendingAnimationEvents = std::move(other.m_pendingAnimationEvents);
                m_pendingServerRoomEvents = std::move(other.m_pendingServerRoomEvents);
                m_pendingMatchEvents = std::move(other.m_pendingMatchEvents);
                m_pendingPlayer2DShootEvents = std::move(other.m_pendingPlayer2DShootEvents);
                m_damageMutex = std::move(other.m_damageMutex);
                m_roomsMutex = std::move(other.m_roomsMutex);

                if (!other.m_roomsMutex)
                {
                    other.m_roomsMutex = std::make_unique<std::mutex>();
                }
            }
            return *this;
        }

        /// Deleted copy constructor.
        ClientAPIData(const ClientAPIData& other) = delete;

        /// Deleted copy assignment operator.
        ClientAPIData& operator=(const ClientAPIData& other) = delete;

        void initialize()
        {
            m_isInitialized.store(true);
        }

        bool isInitialized() const
        {
            return m_isInitialized.load();
        }

        bool isOverlappingAllowed2D() const
        {
            return m_isOverLappingAllowed2D;
        }

        void setOverlapStatus2D(bool status)
        {
            m_isOverLappingAllowed2D = status;
        }

        const std::vector<client::Room>& getCurrentlyActiveRooms() const
        {
            return m_currentlyActiveRooms;
        }

        std::vector<client::Room>& getCurrentlyActiveRooms()
        {
            return m_currentlyActiveRooms;
        }

        void setCurrentlyActiveRooms(std::vector<client::Room>&& rooms)
        {
            m_currentlyActiveRooms = std::move(rooms);
        }

        void setServerClientCount(uint64_t count)
        {
            m_serverClientCount.store(count);
        }

        uint64_t getServerClientCount() const
        {
            return m_serverClientCount.load();
        }

        const std::vector<uint64_t>& getMessageIds() const
        {
            return m_messageIds;
        }

        std::vector<uint64_t>& getMessageIds()
        {
            return m_messageIds;
        }

        std::vector<std::pair<uint64_t, std::function<void()>>>& getCallbacks()
        {
            return m_callbacks;
        }

        std::unique_ptr<std::mutex>& getRoomsMutex()
        {
            return m_roomsMutex;
        }

        const std::unique_ptr<std::mutex>& getRoomsMutex() const
        {
            return m_roomsMutex;
        }

        void pushDamageEvent(DamageEvent event)
        {
            std::lock_guard<std::mutex> lock(*m_damageMutex);
            m_pendingDamageEvents.push_back(std::move(event));
        }

        std::vector<DamageEvent> consumeDamageEvents()
        {
            std::lock_guard<std::mutex> lock(*m_damageMutex);
            return std::move(m_pendingDamageEvents);
        }

        void pushRespawnEvent(RespawnEvent event)
        {
            std::lock_guard<std::mutex> lock(*m_damageMutex);
            m_pendingRespawnEvents.push_back(std::move(event));
        }

        std::vector<RespawnEvent> consumeRespawnEvents()
        {
            std::lock_guard<std::mutex> lock(*m_damageMutex);
            return std::move(m_pendingRespawnEvents);
        }

        void pushLeaderboardEvent(LeaderboardEvent event)
        {
            std::lock_guard<std::mutex> lock(*m_damageMutex);
            m_pendingLeaderboardEvents.push_back(std::move(event));
        }

        std::vector<LeaderboardEvent> consumeLeaderboardEvents()
        {
            std::lock_guard<std::mutex> lock(*m_damageMutex);
            return std::move(m_pendingLeaderboardEvents);
        }

        void pushAudioEvent(AudioEvent event)
        {
            std::lock_guard<std::mutex> lock(*m_damageMutex);
            m_pendingAudioEvents.push_back(std::move(event));
        }

        std::vector<AudioEvent> consumeAudioEvents()
        {
            std::lock_guard<std::mutex> lock(*m_damageMutex);
            return std::move(m_pendingAudioEvents);
        }

        void pushAnimationEvent(AnimationEvent event)
        {
            std::lock_guard<std::mutex> lock(*m_damageMutex);
            m_pendingAnimationEvents.push_back(std::move(event));
        }

        std::vector<AnimationEvent> consumeAnimationEvents()
        {
            std::lock_guard<std::mutex> lock(*m_damageMutex);
            return std::move(m_pendingAnimationEvents);
        }

        void pushServerRoomEvent(ServerRoomEvent event)
        {
            std::lock_guard<std::mutex> lock(*m_damageMutex);
            m_pendingServerRoomEvents.push_back(std::move(event));
        }

        std::vector<ServerRoomEvent> consumeServerRoomEvents()
        {
            std::lock_guard<std::mutex> lock(*m_damageMutex);
            return std::move(m_pendingServerRoomEvents);
        }

        void pushMatchEvent(std::unique_ptr<MatchEvent> event)
        {
            std::lock_guard<std::mutex> lock(*m_damageMutex);
            m_pendingMatchEvents.push_back(std::move(event));
        }

        std::vector<std::unique_ptr<MatchEvent>> consumeMatchEvents()
        {
            std::lock_guard<std::mutex> lock(*m_damageMutex);
            return std::move(m_pendingMatchEvents);
        }

        void pushPlayer2DShootEvent(Player2DShootEvent event)
        {
            std::lock_guard<std::mutex> lock(*m_damageMutex);
            m_pendingPlayer2DShootEvents.push_back(std::move(event));
        }

        std::vector<Player2DShootEvent> consumePlayer2DShootEvents()
        {
            std::lock_guard<std::mutex> lock(*m_damageMutex);
            return std::move(m_pendingPlayer2DShootEvents);
        }

        /// Discard queued state belonging to a removed room. Events without a
        /// room ID belong to the current room because a client joins one room
        /// at a time.
        void discardRoomEvents(uint64_t roomId, bool wasCurrentRoom)
        {
            std::lock_guard<std::mutex> lock(*m_damageMutex);
            std::erase_if(m_pendingAnimationEvents,
                          [roomId](const AnimationEvent& event)
                          { return event.room_id == roomId; });
            std::erase_if(m_pendingServerRoomEvents,
                          [roomId](const ServerRoomEvent& event)
                          { return event.room_id == roomId; });
            std::erase_if(m_pendingMatchEvents,
                          [roomId](const std::unique_ptr<MatchEvent>& event)
                          { return event && event->room_id == roomId; });
            if (wasCurrentRoom)
            {
                m_pendingDamageEvents.clear();
                m_pendingRespawnEvents.clear();
                m_pendingLeaderboardEvents.clear();
                m_pendingAudioEvents.clear();
                m_pendingPlayer2DShootEvents.clear();
            }
        }

    private:
        /// Is the server aware of the client, is "Packet" initialized.
        std::atomic<bool> m_isInitialized{false};

        /// Can the 2D elements overlap each other.
        bool m_isOverLappingAllowed2D = false;

        /// Last server-wide connected client count from info_general.
        std::atomic<uint64_t> m_serverClientCount{0};

        /// Rooms that the client knows about.
        std::vector<client::Room> m_currentlyActiveRooms;

        /// Existing message id's.
        std::vector<uint64_t> m_messageIds;

        /// Currently existing callbacks.
        std::vector<std::pair<uint64_t, std::function<void()>>> m_callbacks;

        /// Pending damage events.
        std::vector<DamageEvent> m_pendingDamageEvents;
        /// Pending respawn events.
        std::vector<RespawnEvent> m_pendingRespawnEvents;
        /// Pending leaderboard stats updates.
        std::vector<LeaderboardEvent> m_pendingLeaderboardEvents;
        /// Pending positional audio events.
        std::vector<AudioEvent> m_pendingAudioEvents;
        std::vector<AnimationEvent> m_pendingAnimationEvents;
        std::vector<ServerRoomEvent> m_pendingServerRoomEvents;
        std::vector<std::unique_ptr<MatchEvent>> m_pendingMatchEvents;
        /// Pending Player 2D shoot events.
        std::vector<Player2DShootEvent> m_pendingPlayer2DShootEvents;
        std::unique_ptr<std::mutex> m_damageMutex;

        // Mutex for room operations.
        std::unique_ptr<std::mutex> m_roomsMutex;
    };

    /// Constructor.
    explicit ClientAPI(ClientConfig data);

    /// Move constructor.
    ClientAPI(ClientAPI&& other);

    /// Move assignment operator.
    ClientAPI& operator=(ClientAPI&& other);

    /// Deleted copy constructor.
    ClientAPI(const ClientAPI& other) = delete;

    /// Deleted copy assignment operator.
    ClientAPI& operator=(const ClientAPI& other) = delete;

    /// Get ReadResult string value.
    /// \param res The ReadResult enum from "readMessage"
    static std::string readResultStr(ReadResult res);

    /// Read incoming message to client.
    ReadResult readMessage(const nx_data& message);
    void addCallback(const std::pair<uint64_t, const std::function<void()>>& callback);

    /// Is the server aware of the client, is the ClientAPI and Packet ready for use.
    bool isInitialized() const
    {
        return m_clientAPIData.isInitialized();
    }

    /// Room stuff
    /// Is client currently in a room.
    /// \return True if the client is currently in the room.
    bool clientInRoom();

    /// The room id of the room that the client is currently in.
    uint64_t clientRoomId();

    uint64_t getNewMessageId();

    void setClientId(uint64_t id)
    {
        m_clientData.setClientId(id);
    }

    std::string getUdpToken() const
    {
        return m_clientData.getUdpToken();
    }

    bool acceptUdpResponseId(uint64_t id)
    {
        return m_clientData.acceptUdpResponseId(id);
    }

    void setUdpToken(std::string token)
    {
        m_clientData.setUdpToken(std::move(token));
    }

    void setBoostTcpSwitchToken(std::string token)
    {
        m_clientData.setBoostTcpSwitchToken(std::move(token));
    }

    std::string takeBoostTcpSwitchToken()
    {
        return m_clientData.takeBoostTcpSwitchToken();
    }

    void setRoomId(uint64_t id)
    {
        m_clientData.setRoomId(id);
    }

    /// Last room ID assigned by the server. Zero when no room is current.
    uint64_t getCurrentRoomId() const
    {
        return m_clientData.getRoomId();
    }

    /// General.
    uint64_t getClientId() const
    {
        return m_clientData.getClientId();
    }

    server::AuthenticationMode getMode() const
    {
        return m_serverData.getMode();
    }

    std::string getClientPassword() const
    {
        return m_serverData.getPassword();
    }

    const std::string& getAccountId() const
    {
        return m_serverData.getAccountId();
    }

    const std::string& getAccountCredential() const
    {
        return m_serverData.getAccountCredential();
    }

    /// Whether new room broadcasts use password-derived encryption.
    bool isMessageEncryptionEnabled() const
    {
        return m_serverData.isMessageEncryptionEnabled();
    }

    /// Toggle password-derived encryption of room broadcasts at runtime.
    /// \note Off by default; encryption only kicks in when enabled.
    void setMessageEncryption(bool enabled)
    {
        m_serverData.setMessageEncryption(enabled);
    }

    /// Optional separate key for room broadcast encryption. When set, broadcasts
    /// are encrypted with this key instead of the connection password, so the
    /// server cannot decrypt room broadcasts even though it knows the password.
    /// The key must be shared out-of-band with every client in the room.
    void setBroadcastEncryptionKey(std::string key)
    {
        m_serverData.setBroadcastEncryptionKey(std::move(key));
    }
    const std::string& getBroadcastEncryptionKey() const
    {
        return m_serverData.getBroadcastEncryptionKey();
    }

    /// Whether the Boost TCP connection uses certificate-based TLS.
    bool isTlsEnabled() const
    {
        return m_serverData.isTlsEnabled();
    }

    /// Toggle TLS transport encryption on/off.
    /// \note Boost TCP captures this setting when the client protocol is
    ///       constructed. TLS authentication mode requires TLS.
    void setTls(bool enabled)
    {
        m_serverData.setTls(enabled);
    }

    const std::string& getServerPublicKeySha256() const
    {
        return m_serverData.getServerPublicKeySha256();
    }

    std::string getClientUsername(uint64_t client_id)
    {
        auto client = getClientFromRoom(client_id);
        return client ? client->getUsername() : "";
    }

    /// Return a snapshot copy of the currently active rooms (thread-safe).
    /// The copy is taken under the room mutex so that reads never race with
    /// the network thread's room updates. Mutating the returned copy has no
    /// effect on the API's internal state.
    std::vector<client::Room> getActiveRooms() const
    {
        std::lock_guard<std::mutex> lock(*m_clientAPIData.getRoomsMutex());
        return m_clientAPIData.getCurrentlyActiveRooms();
    }

    uint64_t getServerClientCount() const
    {
        return m_clientAPIData.getServerClientCount();
    }

    /// Return an owned snapshot copied under the room lock.
    std::unique_ptr<Room> getRoom(uint64_t room_id);

    /// Return an owned session snapshot copied under the room lock.
    std::unique_ptr<ClientSession> getClientFromRoom(uint64_t client_id);

    /// Get a copy of a client's 3D position.
    Vector3f getClientPosition3D(uint64_t client_id);

    struct RemotePlayerSnapshot
    {
        uint64_t id = 0;
        float x = 0.0f, y = 0.0f, z = 0.0f;
        float w = 0.0f, h = 0.0f, d = 0.0f;
        float yaw = 0.0f;
    };

    struct RemoteObject3DSnapshot
    {
        uint64_t id = 0;
        float x = 0.0f, y = 0.0f, z = 0.0f;
        float w = 0.0f, h = 0.0f, d = 0.0f;
    };

    struct RemoteGameItemSnapshot
    {
        uint64_t id = 0;
        std::string item_type;
        float x = 0.0f, y = 0.0f, z = 0.0f;
        float w = 0.0f, h = 0.0f, d = 0.0f;
        std::string status;
        std::string filepath;
    };

    struct ChatSnapshot
    {
        uint64_t sender_id = 0;
        std::string message;
        bool replayed = false;
    };

    std::vector<ChatSnapshot> getChatSnapshot(uint64_t room_id)
    {
        std::lock_guard<std::mutex> lock(*m_clientAPIData.getRoomsMutex());
        std::vector<ChatSnapshot> result;
        for (const auto& room : m_clientAPIData.getCurrentlyActiveRooms())
        {
            if (room.getId() != room_id)
                continue;

            const auto& messages = room.getMessages();
            std::transform(messages.begin(), messages.end(), std::back_inserter(result),
                           [](const Room::Communication& communication)
                           { return ChatSnapshot{communication.getSenderId(), communication.getPayload(),
                                                 communication.wasReplayed()}; });
            break;
        }
        return result;
    }

    std::vector<RemoteObject3DSnapshot>
    getRemoteObjects3DSnapshot(uint64_t room_id);

    std::vector<RemoteGameItemSnapshot> getRemoteGameItemsSnapshot(uint64_t room_id);

    /// Get a snapshot of all remote players in a room.
    /// \param room_id The room to query.
    /// \param my_id The local client id to exclude from results.
    std::vector<RemotePlayerSnapshot> getRemotePlayersSnapshot(uint64_t room_id, uint64_t my_id);

    /// Consume all pending damage events (thread-safe).
    std::vector<DamageEvent> consumeDamageEvents()
    {
        return m_clientAPIData.consumeDamageEvents();
    }

    /// Consume all pending respawn events (thread-safe).
    std::vector<RespawnEvent> consumeRespawnEvents()
    {
        return m_clientAPIData.consumeRespawnEvents();
    }

    /// Consume all pending leaderboard stats updates (thread-safe).
    std::vector<LeaderboardEvent> consumeLeaderboardEvents()
    {
        return m_clientAPIData.consumeLeaderboardEvents();
    }

    /// Consume all pending positional audio events (thread-safe).
    std::vector<AudioEvent> consumeAudioEvents()
    {
        return m_clientAPIData.consumeAudioEvents();
    }

    /// Consume server-authored player animation changes (thread-safe).
    std::vector<AnimationEvent> consumeAnimationEvents()
    {
        return m_clientAPIData.consumeAnimationEvents();
    }

    /// Consume server-authored room events (thread-safe).
    std::vector<ServerRoomEvent> consumeServerRoomEvents()
    {
        return m_clientAPIData.consumeServerRoomEvents();
    }

    /// Consume all pending Player 2D shoot events (thread-safe).
    std::vector<Player2DShootEvent> consumePlayer2DShootEvents()
    {
        return m_clientAPIData.consumePlayer2DShootEvents();
    }

    std::vector<std::unique_ptr<MatchEvent>> consumeMatchEvents()
    {
        return m_clientAPIData.consumeMatchEvents();
    }

    /// Let the program wait until nexilis has created all the rooms.
    std::function<void()> waitUntilRoomsCreated(std::promise<void>& future, const uint16_t max_attempts = 50, const uint16_t timeout = 100);

    /// Set the value of 2D overlapping.
    void setOverLapStatus2D(bool status)
    {
        m_clientAPIData.setOverlapStatus2D(status);
    }

    /// Get the value of 2D overlapping.
    bool isOverlappingAllowed2D() const
    {
        return m_clientAPIData.isOverlappingAllowed2D();
    }

    /// Stuff related to specific connnections.

    /// If the client UDP af_inet connection is ready.
    bool IsInetUDPReady();

    /// If the client TCP af_inet connection is ready.
    bool isInetTCPReady();

    /// If the client boost TCP connection is ready.
    bool isBoostTCPReady();

    /// If the client boost UDP connection is ready.
    bool isBoostUDPReady();

    /// If the client af_unix DGRAM connection is ready.
    bool isUnixDgramReady();

    /// If the client af_unix STREAM connection is ready.
    bool isUnixStreamReady();

    /// Steal the runtime until af_inet UDP connection is ready.
    void waitUntilInetUDPReady();

    /// Steal the runtime until af_inet TCP connection is ready.
    void waitUntilInetTCPReady();

    /// Steal the runtime until boost TCP connection is ready.
    void waitUntilBoostTCPReady();

    /// Steal the runtime until boost UDP connection is ready.
    void waitUntilBoostUDPReady();

    /// Steal the runtime until af_unix DGRAM connection is ready.
    void waitUntilUnixDgramReady();

    /// Steal the runtime until af_unix STREAM connection is ready.
    void waitUntilUnixStreamReady();

    /// af_inet UDP.
    std::string getInetUDPServerAddress() const
    {
        return m_serverData.getInetUDPServerAddress();
    }

    /// Get the af_inet UDP server port number.
    uint16_t getInetUDPServerPortNumber() const
    {
        return m_serverData.getInetUDPServerPort();
    }

    /// af_inet TCP.
    std::string getInetTCPServerAddress() const
    {
        return m_serverData.getInetTCPServerAddress();
    }

    /// Get the af_inet TCP server port number.
    uint16_t getInetTCPServerPortNumber() const
    {
        return m_serverData.getInetTCPServerPort();
    }

    /// boost TCP
    std::string getBoostTCPServerAddress() const
    {
        return m_serverData.getBoostTCPServerAddress();
    }

    /// IPv4 address reached by the initial Boost TCP connection. Empty until connected.
    std::string getConnectedBoostTCPAddress() const
    {
        std::lock_guard<std::mutex> lock(m_connectedBoostTCPAddressMutex);
        return m_connectedBoostTCPAddress;
    }

    void setConnectedBoostTCPAddress(std::string address)
    {
        std::lock_guard<std::mutex> lock(m_connectedBoostTCPAddressMutex);
        m_connectedBoostTCPAddress = std::move(address);
    }

    uint16_t getBoostTCPServerPortNumber() const
    {
        return m_serverData.getBoostTCPServerPortNumber();
    }

    void setBoostTCPPortNumber(uint16_t port)
    {
        m_serverData.setBoostTCPPortNumber(port);
    }

    void setProtocolPort(const std::string& protocol, uint16_t port)
    {
        m_serverData.setProtocolPort(protocol, port);
    }

    /// boost UDP
    std::string getBoostUDPServerAddress() const
    {
        if (m_serverData.getBoostUDPServerAddress() == m_serverData.getBoostTCPServerAddress())
        {
            const auto connectedAddress = getConnectedBoostTCPAddress();
            if (!connectedAddress.empty())
                return connectedAddress;
        }
        return m_serverData.getBoostUDPServerAddress();
    }

    uint16_t getBoostUDPServerPortNumber() const
    {
        return m_serverData.getBoostUDPServerPort();
    }

    /// af_unix DGRAM.
    std::string getUnixDgramPath() const
    {
        return m_serverData.getUnixDgramServerPath();
    }

    /// af_unix STREAM.
    std::string getUnixStreamPath() const
    {
        return m_serverData.getUnixStreamServerPath();
    }

private:
    /// Setters.
    ClientData& getClientData()
    {
        return m_clientData;
    }

    /// Read the command part of the message.
    ReadResult readCommand(boost::json::object json);

    /// Read the callback part of the message.
    void readCallback(boost::json::value callback);

public:
    /// Called when a Player2D shoot command is received.
    void onPlayer2DShoot(uint64_t shooter_id, Vector2f direction)
    {
        Player2DShootEvent event;
        event.shooter_id = shooter_id;
        event.direction_x = direction.x;
        event.direction_y = direction.y;
        m_clientAPIData.pushPlayer2DShootEvent(std::move(event));
    }

private:
    /// The initialization data for the ClientAPI.
    ClientConfig m_serverData;
    ClientData m_clientData;

    mutable std::mutex m_connectedBoostTCPAddressMutex;
    std::string m_connectedBoostTCPAddress;

    // Kinda antipattern but we need to have this.
    std::mutex m_messageIdsMutex;

    ClientAPIData m_clientAPIData;
};

} // namespace nexilis::client

#endif
