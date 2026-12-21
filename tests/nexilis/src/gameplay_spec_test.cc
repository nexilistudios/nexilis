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

#include <gtest/gtest.h>

#include <nexilis/client/packet.hh>
#include <nexilis/room_command_type.hh>
#include <nexilis/server/client_storage.hh>
#include <nexilis/server/command/command.hh>
#include <nexilis/server/gameplay_limits.hh>
#include <nexilis/server/movement.hh>
#include <nexilis/server/room_storage.hh>
#include <nexilis/server/server_json.hh>

#include <boost/json/serialize.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <limits>
#include <optional>
#include <thread>
#include <vector>

using namespace nexilis;

TEST(RoomCreatePacketTest, IncludesSelectedCapacity)
{
    client::ClientConfig config;
    client::ClientAPI api(config);
    api.setClientId(1);
    auto packet = client::Packet::Room::Management::create(
            api, "Shipment Bomb", RoomData::Context::_3D, 8);
    ASSERT_EQ(packet.size(), 16 + 3 + 1 + 2 + 13);
    EXPECT_EQ(packet[16], static_cast<uint8_t>(CommandType::room));
    EXPECT_EQ(packet[18], static_cast<uint8_t>(RoomCommandType::Management::create));
    EXPECT_EQ(packet[19], static_cast<uint8_t>(RoomData::Context::_3D));
    nx_data payload(packet.begin() + 20, packet.end());
    EXPECT_EQ(Util::convertToType<uint16_t>(payload), 8);
    EXPECT_EQ(Util::convertToString(nx_data(payload.begin() + 2, payload.end())),
              "Shipment Bomb");
}

namespace
{

constexpr uint64_t ROOM_ID = 777;
constexpr uint64_t SENDER_ID = 10;
constexpr uint64_t TARGET_ID = 20;
constexpr uint64_t OBJECT_ID = 3400;
constexpr uint64_t MESSAGE_ID = 7;
constexpr float DEFAULT_HEALTH = 100.0f;

/// Minimal server protocol that routes outbound traffic through the user's
/// boost TCP send callback.
class BoostTCPServerProtocol : public NXProtocol
{
public:
    void start() override
    {
    }
    void stop() override
    {
    }
    NXProtocol::Type getType() override
    {
        return NXProtocol::Type::BOOST_TCP_SERVER;
    }
};

/// Deprecated client-selected target/damage packet, used to test rejection.
nx_data legacyShootBytes(uint64_t targetId, float damage)
{
    nx_data bytes{static_cast<uint8_t>(CommandType::room),
                  static_cast<uint8_t>(RoomCommandType::Root::player_3D),
                  static_cast<uint8_t>(RoomCommandType::PlayerType::shoot)};
    auto targetBytes = Util::convertToByteVector(targetId);
    bytes.insert(bytes.end(), targetBytes.begin(), targetBytes.end());
    auto damageBytes = Util::convertToByteVector(damage);
    bytes.insert(bytes.end(), damageBytes.begin(), damageBytes.end());
    return bytes;
}

/// Room command bytes: room / player_3D / set_team / team name.
nx_data setTeamBytes(const std::string& team)
{
    nx_data bytes{static_cast<uint8_t>(CommandType::room),
                  static_cast<uint8_t>(RoomCommandType::Root::player_3D),
                  static_cast<uint8_t>(RoomCommandType::PlayerType::set_team)};
    auto teamBytes = Util::convertToByteVector(team);
    bytes.insert(bytes.end(), teamBytes.begin(), teamBytes.end());
    return bytes;
}

nx_data createGameItemBytes(const Vector3f& position, const Vector3f& dimensions,
                            const std::string& type = "health", const std::string& status = "ready",
                            const std::string& filepath = "items/health.png")
{
    nx_data bytes{static_cast<uint8_t>(CommandType::room),
                  static_cast<uint8_t>(RoomCommandType::Root::game_item),
                  static_cast<uint8_t>(RoomCommandType::GameItemAction::create)};
    for (const auto& vector : {position, dimensions})
    {
        auto encoded = Util::convertToByteVector(vector);
        bytes.insert(bytes.end(), encoded.begin(), encoded.end());
    }
    const std::string fields = type + '\0' + status + '\0' + filepath;
    bytes.insert(bytes.end(), fields.begin(), fields.end());
    return bytes;
}

nx_data gameItemActionBytes(RoomCommandType::GameItemAction action, uint64_t itemId,
                            const std::string& status = "")
{
    nx_data bytes{static_cast<uint8_t>(CommandType::room),
                  static_cast<uint8_t>(RoomCommandType::Root::game_item),
                  static_cast<uint8_t>(action)};
    auto encoded = Util::convertToByteVector(itemId);
    bytes.insert(bytes.end(), encoded.begin(), encoded.end());
    bytes.insert(bytes.end(), status.begin(), status.end());
    return bytes;
}

/// Room command bytes: room / object_2D / create_moving / startingPosition /
/// dimensions / movement / deltaTime / movementType / filepath.
nx_data createMoving2DBytes(Vector2f startingPosition, Vector2f dimensions, Vector2f movement,
                            float deltaTime, MovementType type, const std::string& filepath)
{
    nx_data bytes{static_cast<uint8_t>(CommandType::room),
                  static_cast<uint8_t>(RoomCommandType::Root::object_2D),
                  static_cast<uint8_t>(RoomCommandType::ObjectType::create_moving)};
    auto startBytes = Util::convertToByteVector(startingPosition);
    bytes.insert(bytes.end(), startBytes.begin(), startBytes.end());
    auto dimsBytes = Util::convertToByteVector(dimensions);
    bytes.insert(bytes.end(), dimsBytes.begin(), dimsBytes.end());
    auto moveBytes = Util::convertToByteVector(movement);
    bytes.insert(bytes.end(), moveBytes.begin(), moveBytes.end());
    auto deltaBytes = Util::convertToByteVector(deltaTime);
    bytes.insert(bytes.end(), deltaBytes.begin(), deltaBytes.end());
    bytes.emplace_back(static_cast<uint8_t>(type));
    auto fileBytes = Util::convertToByteVector(filepath);
    bytes.insert(bytes.end(), fileBytes.begin(), fileBytes.end());
    return bytes;
}

/// Room command bytes: room / player_3D / position / position vector.
nx_data player3DPositionBytes(const Vector3f& position)
{
    nx_data bytes{static_cast<uint8_t>(CommandType::room),
                  static_cast<uint8_t>(RoomCommandType::Root::player_3D),
                  static_cast<uint8_t>(RoomCommandType::PlayerType::position)};
    auto vectorBytes = Util::convertToByteVector(position);
    bytes.insert(bytes.end(), vectorBytes.begin(), vectorBytes.end());
    return bytes;
}

/// Room command bytes: room / player_3D / dimension / dimensions vector.
nx_data player3DDimensionBytes(const Vector3f& dimensions)
{
    nx_data bytes{static_cast<uint8_t>(CommandType::room),
                  static_cast<uint8_t>(RoomCommandType::Root::player_3D),
                  static_cast<uint8_t>(RoomCommandType::PlayerType::dimension)};
    auto vectorBytes = Util::convertToByteVector(dimensions);
    bytes.insert(bytes.end(), vectorBytes.begin(), vectorBytes.end());
    return bytes;
}

/// Room command bytes: room / player_2D / position / position vector.
nx_data player2DPositionBytes(const Vector2f& position)
{
    nx_data bytes{static_cast<uint8_t>(CommandType::room),
                  static_cast<uint8_t>(RoomCommandType::Root::player_2D),
                  static_cast<uint8_t>(RoomCommandType::PlayerType::position)};
    auto vectorBytes = Util::convertToByteVector(position);
    bytes.insert(bytes.end(), vectorBytes.begin(), vectorBytes.end());
    return bytes;
}

/// Room command bytes: room / player_2D / dimension / dimensions vector.
nx_data player2DDimensionBytes(const Vector2f& dimensions)
{
    nx_data bytes{static_cast<uint8_t>(CommandType::room),
                  static_cast<uint8_t>(RoomCommandType::Root::player_2D),
                  static_cast<uint8_t>(RoomCommandType::PlayerType::dimension)};
    auto vectorBytes = Util::convertToByteVector(dimensions);
    bytes.insert(bytes.end(), vectorBytes.begin(), vectorBytes.end());
    return bytes;
}

/// Room command bytes: room / player_2D / movement / movement / deltaTime.
nx_data player2DMovementBytes(const Vector2f& movement, float deltaTime)
{
    nx_data bytes{static_cast<uint8_t>(CommandType::room),
                  static_cast<uint8_t>(RoomCommandType::Root::player_2D),
                  static_cast<uint8_t>(RoomCommandType::PlayerType::movement)};
    auto moveBytes = Util::convertToByteVector(movement);
    bytes.insert(bytes.end(), moveBytes.begin(), moveBytes.end());
    auto deltaBytes = Util::convertToByteVector(deltaTime);
    bytes.insert(bytes.end(), deltaBytes.begin(), deltaBytes.end());
    return bytes;
}

/// Room command bytes: room / player_3D / movement / movement / deltaTime.
nx_data player3DMovementBytes(const Vector3f& movement, float deltaTime)
{
    nx_data bytes{static_cast<uint8_t>(CommandType::room),
                  static_cast<uint8_t>(RoomCommandType::Root::player_3D),
                  static_cast<uint8_t>(RoomCommandType::PlayerType::movement)};
    auto moveBytes = Util::convertToByteVector(movement);
    bytes.insert(bytes.end(), moveBytes.begin(), moveBytes.end());
    auto deltaBytes = Util::convertToByteVector(deltaTime);
    bytes.insert(bytes.end(), deltaBytes.begin(), deltaBytes.end());
    return bytes;
}

/// Room command bytes: room / object_2D / create / position / dimensions / filepath.
nx_data createObject2DBytes(const Vector2f& position, const Vector2f& dimensions, const std::string& filepath)
{
    nx_data bytes{static_cast<uint8_t>(CommandType::room),
                  static_cast<uint8_t>(RoomCommandType::Root::object_2D),
                  static_cast<uint8_t>(RoomCommandType::ObjectType::create)};
    auto posBytes = Util::convertToByteVector(position);
    bytes.insert(bytes.end(), posBytes.begin(), posBytes.end());
    auto dimsBytes = Util::convertToByteVector(dimensions);
    bytes.insert(bytes.end(), dimsBytes.begin(), dimsBytes.end());
    auto fileBytes = Util::convertToByteVector(filepath);
    bytes.insert(bytes.end(), fileBytes.begin(), fileBytes.end());
    return bytes;
}

/// Room command bytes: room / object_2D / destroy / objectId.
nx_data destroyObject2DBytes(uint64_t objectId)
{
    nx_data bytes{static_cast<uint8_t>(CommandType::room),
                  static_cast<uint8_t>(RoomCommandType::Root::object_2D),
                  static_cast<uint8_t>(RoomCommandType::ObjectType::destroy)};
    auto idBytes = Util::convertToByteVector(objectId);
    bytes.insert(bytes.end(), idBytes.begin(), idBytes.end());
    return bytes;
}

/// Room command bytes: room / object_2D / move / objectId / move offset.
nx_data moveObject2DBytes(uint64_t objectId, const Vector2f& offset)
{
    nx_data bytes{static_cast<uint8_t>(CommandType::room),
                  static_cast<uint8_t>(RoomCommandType::Root::object_2D),
                  static_cast<uint8_t>(RoomCommandType::ObjectType::move)};
    auto idBytes = Util::convertToByteVector(objectId);
    bytes.insert(bytes.end(), idBytes.begin(), idBytes.end());
    auto offsetBytes = Util::convertToByteVector(offset);
    bytes.insert(bytes.end(), offsetBytes.begin(), offsetBytes.end());
    return bytes;
}

/// Room command bytes: room / object_3D / create / position / dimensions / filepath.
nx_data createObject3DBytes(const Vector3f& position, const Vector3f& dimensions, const std::string& filepath)
{
    nx_data bytes{static_cast<uint8_t>(CommandType::room),
                  static_cast<uint8_t>(RoomCommandType::Root::object_3D),
                  static_cast<uint8_t>(RoomCommandType::ObjectType::create)};
    auto posBytes = Util::convertToByteVector(position);
    bytes.insert(bytes.end(), posBytes.begin(), posBytes.end());
    auto dimsBytes = Util::convertToByteVector(dimensions);
    bytes.insert(bytes.end(), dimsBytes.begin(), dimsBytes.end());
    auto fileBytes = Util::convertToByteVector(filepath);
    bytes.insert(bytes.end(), fileBytes.begin(), fileBytes.end());
    return bytes;
}

/// Room command bytes: room / object_3D / destroy / objectId.
nx_data destroyObject3DBytes(uint64_t objectId)
{
    nx_data bytes{static_cast<uint8_t>(CommandType::room),
                  static_cast<uint8_t>(RoomCommandType::Root::object_3D),
                  static_cast<uint8_t>(RoomCommandType::ObjectType::destroy)};
    auto idBytes = Util::convertToByteVector(objectId);
    bytes.insert(bytes.end(), idBytes.begin(), idBytes.end());
    return bytes;
}

/// Room command bytes: room / object_3D / move / objectId / move offset.
nx_data moveObject3DBytes(uint64_t objectId, const Vector3f& offset)
{
    nx_data bytes{static_cast<uint8_t>(CommandType::room),
                  static_cast<uint8_t>(RoomCommandType::Root::object_3D),
                  static_cast<uint8_t>(RoomCommandType::ObjectType::move)};
    auto idBytes = Util::convertToByteVector(objectId);
    bytes.insert(bytes.end(), idBytes.begin(), idBytes.end());
    auto offsetBytes = Util::convertToByteVector(offset);
    bytes.insert(bytes.end(), offsetBytes.begin(), offsetBytes.end());
    return bytes;
}

/// Room command bytes: room / object_3D / create_moving / startingPosition /
/// dimensions / movement / deltaTime / movementType / filepath.
nx_data createMoving3DBytes(Vector3f startingPosition, Vector3f dimensions, Vector3f movement,
                            float deltaTime, MovementType type, const std::string& filepath)
{
    nx_data bytes{static_cast<uint8_t>(CommandType::room),
                  static_cast<uint8_t>(RoomCommandType::Root::object_3D),
                  static_cast<uint8_t>(RoomCommandType::ObjectType::create_moving)};
    auto startBytes = Util::convertToByteVector(startingPosition);
    bytes.insert(bytes.end(), startBytes.begin(), startBytes.end());
    auto dimsBytes = Util::convertToByteVector(dimensions);
    bytes.insert(bytes.end(), dimsBytes.begin(), dimsBytes.end());
    auto moveBytes = Util::convertToByteVector(movement);
    bytes.insert(bytes.end(), moveBytes.begin(), moveBytes.end());
    auto deltaBytes = Util::convertToByteVector(deltaTime);
    bytes.insert(bytes.end(), deltaBytes.begin(), deltaBytes.end());
    bytes.emplace_back(static_cast<uint8_t>(type));
    auto fileBytes = Util::convertToByteVector(filepath);
    bytes.insert(bytes.end(), fileBytes.begin(), fileBytes.end());
    return bytes;
}

/// A "getting"/"info_rooms" JSON message with a single empty room.
boost::json::object infoRoomsMessage()
{
    boost::json::object roomObj;
    roomObj["name"] = "gameplay_room";
    roomObj["max_size"] = 10;
    roomObj["room_id"] = ROOM_ID;
    roomObj["creator_id"] = SENDER_ID;
    roomObj["context"] = static_cast<uint64_t>(RoomData::Context::_3D);

    boost::json::object json;
    json["command"] = "getting";
    json["type"] = "info_rooms";
    json["callback"] = 0;
    json["rooms"] = boost::json::array{std::move(roomObj)};
    return json;
}

/// A "getting"/"info_rooms" JSON message with a single room whose client list
/// contains one session per entry in `clients` (the shape the server uses when
/// polling existing members).
boost::json::object infoRoomsWithClientsMessage(const std::vector<uint64_t>& clients)
{
    boost::json::array clientArray;
    for (auto id : clients)
    {
        boost::json::object clientObj;
        clientObj["id"] = id;
        clientObj["name"] = "player_" + std::to_string(id);
        clientObj["x"] = 0.0;
        clientObj["y"] = 0.0;
        clientObj["width"] = 1.0;
        clientObj["height"] = 1.0;
        clientArray.emplace_back(std::move(clientObj));
    }

    boost::json::object roomObj;
    roomObj["name"] = "gameplay_room";
    roomObj["max_size"] = 10;
    roomObj["room_id"] = ROOM_ID;
    roomObj["creator_id"] = SENDER_ID;
    roomObj["context"] = static_cast<uint64_t>(RoomData::Context::_3D);
    if (!clientArray.empty())
        roomObj["clients"] = std::move(clientArray);

    boost::json::object json;
    json["command"] = "getting";
    json["type"] = "info_rooms";
    json["callback"] = 0;
    json["rooms"] = boost::json::array{std::move(roomObj)};
    return json;
}

/// Deliver a JSON command message to the client as raw wire bytes.
client::ReadResult readClientMessage(client::ClientAPI& api, const boost::json::object& json)
{
    auto serialized = boost::json::serialize(json);
    nx_data bytes(serialized.begin(), serialized.end());
    bytes.emplace_back('\n');
    return api.readMessage(bytes);
}

/// Room command bytes: room / player_2D / shoot / direction vector.
nx_data player2DShootBytes(const Vector2f& direction)
{
    nx_data bytes{static_cast<uint8_t>(CommandType::room),
                  static_cast<uint8_t>(RoomCommandType::Root::player_2D),
                  static_cast<uint8_t>(RoomCommandType::PlayerType::shoot)};
    auto encoded = Util::convertToByteVector(direction);
    bytes.insert(bytes.end(), encoded.begin(), encoded.end());
    return bytes;
}

/// Room command bytes: room / player_3D / audio_event / sound / position.
nx_data player3DAudioEventBytes(uint8_t sound, const Vector3f& position)
{
    nx_data bytes{static_cast<uint8_t>(CommandType::room),
                  static_cast<uint8_t>(RoomCommandType::Root::player_3D),
                  static_cast<uint8_t>(RoomCommandType::PlayerType::audio_event),
                  sound};
    auto encoded = Util::convertToByteVector(position);
    bytes.insert(bytes.end(), encoded.begin(), encoded.end());
    return bytes;
}

/// Room command bytes: room / player_3D / match_action / action.
nx_data matchActionBytes(uint8_t action)
{
    return {static_cast<uint8_t>(CommandType::room),
            static_cast<uint8_t>(RoomCommandType::Root::player_3D),
            static_cast<uint8_t>(RoomCommandType::PlayerType::match_action),
            action};
}

/// Parse wire JSON bytes (dropping the trailing newline, if any) to an object.
boost::json::object parseMessage(const nx_data& data)
{
    nx_data jsonData = data;
    if (!jsonData.empty() && jsonData.back() == '\n')
    {
        jsonData.pop_back();
    }
    return Json::convertToJSON(jsonData);
}

class GameplaySpecTest : public ::testing::Test
{
protected:
    void SetUp() override
    {
        server::RoomStorage::clear();
        server::ClientStorage::clear();

        // Legacy tests fire shots back-to-back; disable the default
        // shooting rate limit so it does not interfere. Bind the live config
        // now: GameplayLimits::get() otherwise keeps pointing at the previous
        // fixture's destroyed settings until the next command dispatch.
        command.getServerConfig().getGameplayLimits().setMaxShootingRate(0.0f);
        server::GameplayLimits::_initialize(command.getServerConfig().getGameplayLimits());

        auto sender = std::make_unique<server::User>(SENDER_ID, "127.0.0.1");
        auto target = std::make_unique<server::User>(TARGET_ID, "127.0.0.2");
        m_sender = sender.get();
        m_target = target.get();
        server::ClientStorage::add(std::move(sender));
        server::ClientStorage::add(std::move(target));
    }

    void TearDown() override
    {
        server::RoomStorage::clear();
        server::ClientStorage::clear();
    }

    server::ServerConfig settings;
    BoostTCPServerProtocol protocol;
    server::Command command{settings};

    server::User* m_sender = nullptr;
    server::User* m_target = nullptr;
    std::optional<server::Room::ShotHit> m_nextHit;

    /// The test handler resolves a fixed aim packet to the requested server hit.
    nx_data shootBytes(uint64_t targetId, float damage)
    {
        m_nextHit = server::Room::ShotHit{targetId, damage};
        nx_data bytes{static_cast<uint8_t>(CommandType::room),
                      static_cast<uint8_t>(RoomCommandType::Root::player_3D),
                      static_cast<uint8_t>(RoomCommandType::PlayerType::shoot)};
        auto direction = Util::convertToByteVector(Vector3f{0.0f, 0.0f, -1.0f});
        bytes.insert(bytes.end(), direction.begin(), direction.end());
        bytes.emplace_back(1); // weapon slot
        bytes.emplace_back(0); // fire
        return bytes;
    }

    /// Put both clients in a stored room. Every member gets a no-op outbound
    /// callback so broadcasts report success.
    void setUpRoom(bool allowLegacyMovement = true)
    {
        server::RoomStorage::add(server::Room(RoomData(SENDER_ID, "gameplay_room", ROOM_ID)));
        auto room = server::RoomStorage::getRoomById(ROOM_ID);
        room->joinRoom(SENDER_ID);
        m_sender->setRoomId(ROOM_ID);
        m_sender->setBoostTCPSend([](const nx_data&) {});

        room->joinRoom(TARGET_ID);
        m_target->setRoomId(ROOM_ID);
        m_target->setBoostTCPSend([](const nx_data&) {});

        // Client position requests are disabled by default, so the legacy
        // position tests must opt in and accept their requested positions.
        room->setClientPositionAllowed(true);
        room->setPosition3DHandler([](uint64_t, const Vector3f&, float)
                                   { return true; });
        room->setPosition2DHandler([](uint64_t, const Vector2f&)
                                   { return true; });
        room->setDimension3DHandler([](uint64_t, const Vector3f&)
                                    { return true; });
        room->setDimension2DHandler([](uint64_t, const Vector2f&)
                                    { return true; });
        room->setShot2DHandler([](uint64_t, const Vector2f&)
                               { return true; });
        // These legacy movement tests intentionally exercise client-declared motion.
        if (allowLegacyMovement)
            room->setLegacyClientMovementAllowed(true);
        room->setShotHandler([this](uint64_t, const Vector3f&, uint8_t, uint8_t)
                             { return m_nextHit; });
        room->setCombatHandler([](uint64_t, uint64_t)
                               { return true; });
    }

    /// Object mutations are disabled by default, so object tests opt in.
    void allowClientObjects()
    {
        auto room = server::RoomStorage::getRoomById(ROOM_ID);
        room->setClientObjectCreationAllowed(true);
        room->setObject2DCreationHandler([](uint64_t, const Vector2f&, const Vector2f&,
                                            const std::string&)
                                         { return true; });
        room->setObject3DCreationHandler([](uint64_t, const Vector3f&, const Vector3f&,
                                            const std::string&)
                                         { return true; });
        room->setMovingObject2DCreationHandler([](uint64_t, const Vector2f&,
                                                  const Vector2f&, const std::string&,
                                                  const Vector2f&, float, MovementType,
                                                  const Vector2f&)
                                               { return true; });
        room->setMovingObject3DCreationHandler([](uint64_t, const Vector3f&,
                                                  const Vector3f&, const std::string&,
                                                  const Vector3f&, float, MovementType,
                                                  const Vector3f&)
                                               { return true; });
        room->setObject2DMutationHandler([](uint64_t, uint64_t,
                                            server::Room::ObjectMutation,
                                            const std::optional<Vector2f>&)
                                         { return true; });
        room->setObject3DMutationHandler([](uint64_t, uint64_t,
                                            server::Room::ObjectMutation,
                                            const std::optional<Vector3f>&)
                                         { return true; });
    }

    void allowClientGameItems()
    {
        auto room = server::RoomStorage::getRoomById(ROOM_ID);
        room->setClientGameItemCreationAllowed(true);
        room->setGameItemCreationHandler([](uint64_t, const Vector3f&, const Vector3f&,
                                            const std::string&, const std::string&,
                                            const std::string&)
                                         { return true; });
        room->setGameItemMutationHandler([](uint64_t, uint64_t,
                                            server::Room::GameItemMutation,
                                            const std::string&)
                                         { return true; });
    }

    /// Put the shooter and the target on opposing teams. The shoot command only
    /// accepts damage dealt to a member of another team.
    void setUpOpposingTeams()
    {
        auto room = server::RoomStorage::getRoomById(ROOM_ID);
        room->setPlayerTeam(SENDER_ID, "Terrorist");
        room->setPlayerTeam(TARGET_ID, "Counter Terrorist");
    }

    /// Drop the target to `health` without going through the shoot command.
    /// A single shot is capped at 35 damage, so a full health target never dies
    /// in one hit and the kill tests need a weakened target first.
    void setTargetHealth(float health)
    {
        server::RoomStorage::getRoomById(ROOM_ID)->damagePlayer(TARGET_ID, DEFAULT_HEALTH - health);
    }

    server::CommandResult read(const nx_data& bytes, server::User& user)
    {
        return command.read(bytes, user, protocol, MESSAGE_ID);
    }

    /// Collect all JSON messages sent to a client via its boost TCP callback.
    std::vector<boost::json::object> receivedMessages(server::User& client)
    {
        std::vector<boost::json::object> messages;
        client.setBoostTCPSend([&messages](const nx_data& data)
                               { messages.emplace_back(parseMessage(data)); });
        return messages;
    }
};

// ---------------------------------------------------------------------------
// Room delivery
// ---------------------------------------------------------------------------

TEST_F(GameplaySpecTest, RoomSendSkipsStaleIdAndContinuesDelivery)
{
    setUpRoom();
    auto room = server::RoomStorage::getRoomById(ROOM_ID);
    // A stale ID must not prevent delivery to active members.
    room->joinRoom(999);
    const nx_data data{1, 2, 3};
    unsigned senderSends = 0;
    unsigned targetSends = 0;
    m_sender->setBoostTCPSend([&](const nx_data& sent)
                              {
        EXPECT_EQ(sent, data);
        ++senderSends; });
    m_target->setBoostTCPSend([&](const nx_data& sent)
                              {
        EXPECT_EQ(sent, data);
        ++targetSends; });

    EXPECT_FALSE(server::Command::sendRoomCommand(data, *m_sender, protocol));
    EXPECT_EQ(senderSends, 1);
    EXPECT_EQ(targetSends, 1);
}

TEST_F(GameplaySpecTest, RoomSendHandlesClientRemovedBeforeItsTurn)
{
    setUpRoom();
    bool targetSent = false;
    m_target->setBoostTCPSend([&](const nx_data&)
                              { targetSent = true; });
    m_sender->setBoostTCPSend([](const nx_data&)
                              { EXPECT_TRUE(server::ClientStorage::remove(TARGET_ID)); });

    EXPECT_FALSE(server::Command::sendRoomCommand({1, 2, 3}, *m_sender, protocol));
    EXPECT_FALSE(targetSent);
    EXPECT_FALSE(server::ClientStorage::contains(TARGET_ID));
    m_target = nullptr;
}

// ---------------------------------------------------------------------------
// Dead-player gameplay gate
// ---------------------------------------------------------------------------

TEST_F(GameplaySpecTest, DeadPlayerGameplayCommandsRejectedByDefault)
{
    setUpRoom();
    allowClientObjects();
    allowClientGameItems();
    auto room = server::RoomStorage::getRoomById(ROOM_ID);
    room->setAvailableTeams({"Terrorist"});
    room->setTeamSelectionHandler([](uint64_t, const std::string&)
                                  { return true; });
    room->setAudioEventHandler([](uint64_t, uint8_t, const Vector3f&)
                               { return true; });
    int actions = 0;
    room->setActionHandler([&actions](server::Room&, uint64_t, uint8_t)
                           {
                               ++actions;
                               return true; });
    room->setBroadcastHandler([](uint64_t, const std::string&, bool)
                              { return true; });

    EXPECT_TRUE(room->isPlayerAlive(SENDER_ID));
    EXPECT_FALSE(room->canDeadPlayersAct());
    room->damagePlayer(SENDER_ID, DEFAULT_HEALTH);
    EXPECT_FALSE(room->isPlayerAlive(SENDER_ID));
    EXPECT_FALSE(room->canPlayerAct(SENDER_ID));

    // All gameplay paths are denied before their handlers run.
    EXPECT_EQ(read(player3DPositionBytes({1.0f, 0.0f, 0.0f}), *m_sender),
              server::CommandResult::invalid_input);
    EXPECT_EQ(read(player2DPositionBytes({1.0f, 0.0f}), *m_sender),
              server::CommandResult::invalid_input);
    EXPECT_EQ(read(player3DMovementBytes({10.0f, 0.0f, 0.0f}, 0.1f), *m_sender),
              server::CommandResult::invalid_input);
    EXPECT_EQ(read(player2DMovementBytes({1.0f, 0.0f}, 0.1f), *m_sender),
              server::CommandResult::invalid_input);
    EXPECT_EQ(read(player3DDimensionBytes({1.0f, 2.0f, 3.0f}), *m_sender),
              server::CommandResult::invalid_input);
    EXPECT_EQ(read(player2DDimensionBytes({1.0f, 2.0f}), *m_sender),
              server::CommandResult::invalid_input);
    EXPECT_EQ(read(shootBytes(TARGET_ID, 25.0f), *m_sender),
              server::CommandResult::invalid_input);
    EXPECT_EQ(read(player2DShootBytes({1.0f, 0.0f}), *m_sender),
              server::CommandResult::invalid_input);
    EXPECT_EQ(read(setTeamBytes("Terrorist"), *m_sender),
              server::CommandResult::invalid_input);
    EXPECT_EQ(read(player3DAudioEventBytes(1, {1.0f, 2.0f, 3.0f}), *m_sender),
              server::CommandResult::invalid_input);
    EXPECT_EQ(read(matchActionBytes(1), *m_sender),
              server::CommandResult::invalid_input);
    EXPECT_EQ(read(createObject3DBytes({1.0f, 2.0f, 3.0f}, {1.0f, 1.0f, 1.0f},
                                       "objects/test.png"),
                   *m_sender),
              server::CommandResult::invalid_input);
    EXPECT_EQ(read(createGameItemBytes({1.0f, 2.0f, 3.0f}, {1.0f, 1.0f, 1.0f}), *m_sender),
              server::CommandResult::invalid_input);
    EXPECT_EQ(actions, 0);
    EXPECT_FLOAT_EQ(m_sender->getObject3D().getPosition().x, 0.0f);

    // Chat and information requests stay usable while dead.
    const nx_data getClientIdBytes{static_cast<uint8_t>(CommandType::getting), 0, 0};
    EXPECT_EQ(read(getClientIdBytes, *m_sender), server::CommandResult::success);
    nx_data broadcastBytes{static_cast<uint8_t>(CommandType::room),
                           static_cast<uint8_t>(RoomCommandType::Root::communication),
                           static_cast<uint8_t>(RoomCommandType::Communication::broadcast)};
    const std::string message = "waiting for respawn";
    broadcastBytes.insert(broadcastBytes.end(), message.begin(), message.end());
    EXPECT_EQ(read(broadcastBytes, *m_sender), server::CommandResult::success);
}

TEST_F(GameplaySpecTest, DeadPlayerGameplayCanBeReenabledOrResetByRespawn)
{
    setUpRoom();
    auto room = server::RoomStorage::getRoomById(ROOM_ID);
    int actions = 0;
    room->setActionHandler([&actions](server::Room&, uint64_t, uint8_t)
                           {
                               ++actions;
                               return true; });

    room->damagePlayer(SENDER_ID, DEFAULT_HEALTH);
    EXPECT_EQ(read(matchActionBytes(1), *m_sender), server::CommandResult::invalid_input);
    EXPECT_EQ(actions, 0);

    room->setDeadPlayersCanAct(true);
    EXPECT_TRUE(room->canDeadPlayersAct());
    EXPECT_TRUE(room->canPlayerAct(SENDER_ID));
    EXPECT_EQ(read(matchActionBytes(1), *m_sender), server::CommandResult::success);
    EXPECT_EQ(actions, 1);

    room->setDeadPlayersCanAct(false);
    room->resetPlayerHealth(SENDER_ID);
    EXPECT_TRUE(room->isPlayerAlive(SENDER_ID));
    EXPECT_EQ(read(matchActionBytes(1), *m_sender), server::CommandResult::success);
    EXPECT_EQ(actions, 2);
}

// ---------------------------------------------------------------------------
// Shoot / damage
// ---------------------------------------------------------------------------

TEST_F(GameplaySpecTest, ShootFailsWhenNotInRoom)
{
    // The shooter has not joined any room (room id stays 0).
    EXPECT_EQ(read(shootBytes(TARGET_ID, 25.0f), *m_sender), server::CommandResult::error);
}

TEST_F(GameplaySpecTest, ShootInsufficientPayloadFails)
{
    setUpRoom();
    nx_data bytes{static_cast<uint8_t>(CommandType::room),
                  static_cast<uint8_t>(RoomCommandType::Root::player_3D),
                  static_cast<uint8_t>(RoomCommandType::PlayerType::shoot)};
    EXPECT_EQ(read(bytes, *m_sender), server::CommandResult::invalid_input);
}

TEST_F(GameplaySpecTest, ShootRequiresServerHitResolver)
{
    setUpRoom();
    setUpOpposingTeams();
    auto room = server::RoomStorage::getRoomById(ROOM_ID);
    room->setShotHandler({});

    EXPECT_EQ(read(shootBytes(TARGET_ID, 25.0f), *m_sender),
              server::CommandResult::invalid_input);
    EXPECT_EQ(read(legacyShootBytes(TARGET_ID, 25.0f), *m_sender),
              server::CommandResult::invalid_input);
    EXPECT_FLOAT_EQ(room->getPlayerHealth(TARGET_ID), DEFAULT_HEALTH);
}

TEST_F(GameplaySpecTest, ShootRejectsClientSelectedHitWithHandler)
{
    setUpRoom();
    setUpOpposingTeams();
    auto room = server::RoomStorage::getRoomById(ROOM_ID);

    EXPECT_EQ(read(legacyShootBytes(TARGET_ID, 35.0f), *m_sender),
              server::CommandResult::invalid_input);
    EXPECT_FLOAT_EQ(room->getPlayerHealth(TARGET_ID), DEFAULT_HEALTH);
}

TEST_F(GameplaySpecTest, ShootRequiresCombatApproval)
{
    setUpRoom();
    setUpOpposingTeams();
    auto room = server::RoomStorage::getRoomById(ROOM_ID);
    auto targetMessages = receivedMessages(*m_target);
    room->setCombatHandler({});

    EXPECT_FALSE(room->canDamage(SENDER_ID, TARGET_ID));
    EXPECT_EQ(read(shootBytes(TARGET_ID, 25.0f), *m_sender),
              server::CommandResult::invalid_input);
    EXPECT_FLOAT_EQ(room->getPlayerHealth(TARGET_ID), DEFAULT_HEALTH);
    EXPECT_TRUE(targetMessages.empty());

    room->setCombatHandler([](uint64_t, uint64_t)
                           { return false; });
    EXPECT_EQ(read(shootBytes(TARGET_ID, 25.0f), *m_sender),
              server::CommandResult::invalid_input);
    EXPECT_FLOAT_EQ(room->getPlayerHealth(TARGET_ID), DEFAULT_HEALTH);
    EXPECT_TRUE(targetMessages.empty());

    room->setCombatHandler([](uint64_t shooterId, uint64_t targetId)
                           { return shooterId == SENDER_ID && targetId == TARGET_ID; });
    EXPECT_EQ(read(shootBytes(TARGET_ID, 25.0f), *m_sender), server::CommandResult::success);
    EXPECT_FLOAT_EQ(room->getPlayerHealth(TARGET_ID), DEFAULT_HEALTH - 25.0f);
    EXPECT_EQ(targetMessages.size(), 1);
}

TEST_F(GameplaySpecTest, ShootRoomNotFoundFails)
{
    // The shooter claims to be in a room that is not stored on the server.
    m_sender->setRoomId(ROOM_ID);
    EXPECT_EQ(read(shootBytes(TARGET_ID, 25.0f), *m_sender), server::CommandResult::failure);
}

TEST_F(GameplaySpecTest, ShootTargetNotInRoomFails)
{
    setUpRoom();
    // Only the sender is a member of the room; the target is not.
    auto room = server::RoomStorage::getRoomById(ROOM_ID);
    room->leaveRoom(TARGET_ID);

    EXPECT_EQ(read(shootBytes(TARGET_ID, 25.0f), *m_sender), server::CommandResult::failure);
}

TEST_F(GameplaySpecTest, ShootAppliesDamageAndBroadcastsHit)
{
    setUpRoom();
    setUpOpposingTeams();
    auto targetMessages = receivedMessages(*m_target);

    ASSERT_EQ(read(shootBytes(TARGET_ID, 25.0f), *m_sender), server::CommandResult::success);

    auto room = server::RoomStorage::getRoomById(ROOM_ID);
    EXPECT_FLOAT_EQ(room->getPlayerHealth(TARGET_ID), DEFAULT_HEALTH - 25.0f);

    // A non-lethal hit never records kills/deaths or invokes the death path.
    EXPECT_EQ(room->getPlayerKills(SENDER_ID), 0);
    EXPECT_EQ(room->getPlayerDeaths(TARGET_ID), 0);

    ASSERT_EQ(targetMessages.size(), 1);
    const auto& msg = targetMessages[0];
    EXPECT_EQ(msg.at("command").as_string(), "room");
    EXPECT_EQ(msg.at("type").as_string(), "player_3D");
    EXPECT_EQ(msg.at("action").as_string(), "shoot");
    EXPECT_EQ(Util::toUint64(msg.at("room_id")), ROOM_ID);
    EXPECT_EQ(Util::toUint64(msg.at("client_id")), SENDER_ID);
    EXPECT_EQ(Util::toUint64(msg.at("target_id")), TARGET_ID);
    EXPECT_DOUBLE_EQ(msg.at("damage").as_double(), 25.0);
    EXPECT_DOUBLE_EQ(msg.at("new_health").as_double(), DEFAULT_HEALTH - 25.0);
    EXPECT_EQ(Util::toUint64(msg.at("callback")), MESSAGE_ID);
}

TEST_F(GameplaySpecTest, ShootKillTriggersDeathPathAndRecordsStats)
{
    setUpRoom();
    setUpOpposingTeams();
    auto targetMessages = receivedMessages(*m_target);

    // The application's death handler is responsible for recording the kill
    // stats (the shoot command only raises the event once the hit is lethal).
    std::vector<std::pair<uint64_t, uint64_t>> deaths;
    server::RoomStorage::getRoomById(ROOM_ID)->setDeathHandler(
            [&deaths](server::Room& room, uint64_t killerId, uint64_t victimId)
            {
                room.recordKill(killerId, victimId);
                deaths.emplace_back(killerId, victimId);
            });

    // A single shot is capped at 35 damage, so bring the target down to the
    // health one legal shot can take away first.
    setTargetHealth(30.0f);

    ASSERT_EQ(read(shootBytes(TARGET_ID, 30.0f), *m_sender), server::CommandResult::success);

    auto room = server::RoomStorage::getRoomById(ROOM_ID);
    EXPECT_FLOAT_EQ(room->getPlayerHealth(TARGET_ID), 0.0f);
    EXPECT_EQ(room->getPlayerKills(SENDER_ID), 1);
    EXPECT_EQ(room->getPlayerDeaths(TARGET_ID), 1);

    ASSERT_EQ(deaths.size(), 1);
    EXPECT_EQ(deaths[0].first, SENDER_ID);
    EXPECT_EQ(deaths[0].second, TARGET_ID);

    // The hit broadcast reports the target at zero health.
    ASSERT_EQ(targetMessages.size(), 1);
    EXPECT_DOUBLE_EQ(targetMessages[0].at("new_health").as_double(), 0.0);
}

TEST_F(GameplaySpecTest, ShootOnDeadTargetDoesNotRecordSecondKill)
{
    setUpRoom();
    setUpOpposingTeams();

    std::vector<std::pair<uint64_t, uint64_t>> deaths;
    server::RoomStorage::getRoomById(ROOM_ID)->setDeathHandler(
            [&deaths](server::Room& room, uint64_t killerId, uint64_t victimId)
            {
                room.recordKill(killerId, victimId);
                deaths.emplace_back(killerId, victimId);
            });

    setTargetHealth(30.0f);

    ASSERT_EQ(read(shootBytes(TARGET_ID, 30.0f), *m_sender), server::CommandResult::success);
    // Second shot at the already-dead (not yet respawned) target is a no-op.
    ASSERT_EQ(read(shootBytes(TARGET_ID, 30.0f), *m_sender), server::CommandResult::success);

    auto room = server::RoomStorage::getRoomById(ROOM_ID);
    EXPECT_FLOAT_EQ(room->getPlayerHealth(TARGET_ID), 0.0f);
    EXPECT_EQ(room->getPlayerKills(SENDER_ID), 1);
    EXPECT_EQ(room->getPlayerDeaths(TARGET_ID), 1);
    EXPECT_EQ(deaths.size(), 1);
}

// ---------------------------------------------------------------------------
// Shoot validation (teams, damage cap)
// ---------------------------------------------------------------------------

TEST_F(GameplaySpecTest, ShootRequiresOpposingTeams)
{
    setUpRoom();

    // Nobody has a team yet, so the shot is rejected.
    EXPECT_EQ(read(shootBytes(TARGET_ID, 25.0f), *m_sender), server::CommandResult::invalid_input);

    auto room = server::RoomStorage::getRoomById(ROOM_ID);
    room->setPlayerTeam(SENDER_ID, "Terrorist");
    room->setPlayerTeam(TARGET_ID, "Terrorist");

    // Teammates can not damage each other either.
    EXPECT_EQ(read(shootBytes(TARGET_ID, 25.0f), *m_sender), server::CommandResult::invalid_input);
    EXPECT_FLOAT_EQ(room->getPlayerHealth(TARGET_ID), DEFAULT_HEALTH);

    room->setPlayerTeam(TARGET_ID, "Counter Terrorist");

    ASSERT_EQ(read(shootBytes(TARGET_ID, 25.0f), *m_sender), server::CommandResult::success);
    EXPECT_FLOAT_EQ(room->getPlayerHealth(TARGET_ID), DEFAULT_HEALTH - 25.0f);
}

TEST_F(GameplaySpecTest, ShootClampsDamageAbovePerShotCap)
{
    setUpRoom();
    setUpOpposingTeams();

    ASSERT_EQ(read(shootBytes(TARGET_ID, 35.1f), *m_sender), server::CommandResult::success);

    auto room = server::RoomStorage::getRoomById(ROOM_ID);
    EXPECT_FLOAT_EQ(room->getPlayerHealth(TARGET_ID), DEFAULT_HEALTH - 35.0f);
}

TEST_F(GameplaySpecTest, ShootRejectsSelfTargetingAndNonPositiveDamage)
{
    setUpRoom();
    setUpOpposingTeams();

    EXPECT_EQ(read(shootBytes(SENDER_ID, 25.0f), *m_sender), server::CommandResult::invalid_input);
    EXPECT_EQ(read(shootBytes(TARGET_ID, 0.0f), *m_sender), server::CommandResult::invalid_input);

    auto room = server::RoomStorage::getRoomById(ROOM_ID);
    EXPECT_FLOAT_EQ(room->getPlayerHealth(TARGET_ID), DEFAULT_HEALTH);
}

TEST_F(GameplaySpecTest, ShootHandlerReceivesServerOwnedOrigin)
{
    setUpRoom();
    setUpOpposingTeams();
    m_sender->getObject3D().setPosition({1.0f, 2.0f, 3.0f});

    Vector3f observedOrigin;
    auto room = server::RoomStorage::getRoomById(ROOM_ID);
    room->setShotHandler(
            [this, &observedOrigin](server::Room&, uint64_t shooterId,
                                    const Vector3f& origin, const Vector3f&,
                                    uint8_t, uint8_t)
            {
                EXPECT_EQ(shooterId, SENDER_ID);
                observedOrigin = origin;
                return m_nextHit;
            });

    ASSERT_EQ(read(shootBytes(TARGET_ID, 25.0f), *m_sender),
              server::CommandResult::success);
    EXPECT_FLOAT_EQ(observedOrigin.x, 1.0f);
    EXPECT_FLOAT_EQ(observedOrigin.y, 2.0f);
    EXPECT_FLOAT_EQ(observedOrigin.z, 3.0f);

    // The ID-only resolver also uses the shooter's server-owned position.
    const Vector3f direction{0.0f, 0.0f, -1.0f};
    EXPECT_TRUE(room->resolveShot(SENDER_ID, direction, 1, 0).has_value());
    EXPECT_FLOAT_EQ(observedOrigin.x, 1.0f);
    EXPECT_FLOAT_EQ(observedOrigin.y, 2.0f);
    EXPECT_FLOAT_EQ(observedOrigin.z, 3.0f);
}

TEST_F(GameplaySpecTest, ShootRejectsZeroDirectionAndNormalizesNonUnitDirection)
{
    setUpRoom();
    setUpOpposingTeams();
    m_sender->getObject3D().setPosition({0.0f, 0.0f, 0.0f});

    Vector3f observedDirection;
    auto room = server::RoomStorage::getRoomById(ROOM_ID);
    room->setShotHandler(
            [&](server::Room&, uint64_t, const Vector3f&, const Vector3f& direction,
                uint8_t, uint8_t)
            {
                observedDirection = direction;
                return m_nextHit;
            });

    auto makeShoot = [](const Vector3f& direction)
    {
        nx_data bytes{static_cast<uint8_t>(CommandType::room),
                      static_cast<uint8_t>(RoomCommandType::Root::player_3D),
                      static_cast<uint8_t>(RoomCommandType::PlayerType::shoot)};
        auto dir = Util::convertToByteVector(direction);
        bytes.insert(bytes.end(), dir.begin(), dir.end());
        bytes.emplace_back(1); // weapon slot
        bytes.emplace_back(0); // fire
        return bytes;
    };

    // Zero direction must not reach the handler.
    EXPECT_EQ(read(makeShoot({0.0f, 0.0f, 0.0f}), *m_sender),
              server::CommandResult::invalid_input);

    // A non-unit direction is normalized before dispatch.
    m_nextHit = server::Room::ShotHit{TARGET_ID, 25.0f};
    ASSERT_EQ(read(makeShoot({0.0f, 0.0f, -1000000.0f}), *m_sender),
              server::CommandResult::success);
    EXPECT_FLOAT_EQ(observedDirection.x, 0.0f);
    EXPECT_FLOAT_EQ(observedDirection.y, 0.0f);
    EXPECT_FLOAT_EQ(observedDirection.z, -1.0f);

    EXPECT_FLOAT_EQ(room->getPlayerHealth(TARGET_ID), DEFAULT_HEALTH - 25.0f);
}

TEST_F(GameplaySpecTest, ShootRejectsUnknownActionWithoutConsumingCooldown)
{
    setUpRoom();
    setUpOpposingTeams();
    command.getServerConfig().getGameplayLimits().setMaxShootingRate(1.0f);

    int handlerCalls = 0;
    auto room = server::RoomStorage::getRoomById(ROOM_ID);
    room->setShotHandler(
            [&](server::Room&, uint64_t, const Vector3f&, const Vector3f&, uint8_t, uint8_t)
            {
                ++handlerCalls;
                return m_nextHit;
            });

    nx_data unknownAction{static_cast<uint8_t>(CommandType::room),
                          static_cast<uint8_t>(RoomCommandType::Root::player_3D),
                          static_cast<uint8_t>(RoomCommandType::PlayerType::shoot)};
    auto direction = Util::convertToByteVector(Vector3f{0.0f, 0.0f, -1.0f});
    unknownAction.insert(unknownAction.end(), direction.begin(), direction.end());
    unknownAction.emplace_back(1);   // slot
    unknownAction.emplace_back(200); // invalid action (must not bypass cooldown)

    EXPECT_EQ(read(unknownAction, *m_sender), server::CommandResult::invalid_input);
    EXPECT_EQ(handlerCalls, 0);

    // Unknown action must not have consumed the fire cooldown.
    m_nextHit = server::Room::ShotHit{TARGET_ID, 25.0f};
    ASSERT_EQ(read(shootBytes(TARGET_ID, 25.0f), *m_sender), server::CommandResult::success);
    EXPECT_EQ(handlerCalls, 1);
    EXPECT_FLOAT_EQ(room->getPlayerHealth(TARGET_ID), DEFAULT_HEALTH - 25.0f);
}

TEST_F(GameplaySpecTest, ShootReloadActionIsAcceptedAndDoesNotConsumeFireCooldown)
{
    setUpRoom();
    setUpOpposingTeams();
    command.getServerConfig().getGameplayLimits().setMaxShootingRate(1.0f);

    int handlerCalls = 0;
    uint8_t observedAction = 255;
    auto room = server::RoomStorage::getRoomById(ROOM_ID);
    room->setShotHandler(
            [&](server::Room&, uint64_t, const Vector3f&, const Vector3f&, uint8_t, uint8_t action)
            {
                ++handlerCalls;
                observedAction = action;
                return std::nullopt; // reload resolves to no hit
            });

    // Reload packet: zero direction, action = 1 (matches client reload encoding).
    nx_data reload{static_cast<uint8_t>(CommandType::room),
                   static_cast<uint8_t>(RoomCommandType::Root::player_3D),
                   static_cast<uint8_t>(RoomCommandType::PlayerType::shoot)};
    auto direction = Util::convertToByteVector(Vector3f{0.0f, 0.0f, 0.0f});
    reload.insert(reload.end(), direction.begin(), direction.end());
    reload.emplace_back(1); // slot
    reload.emplace_back(1); // reload

    EXPECT_EQ(read(reload, *m_sender), server::CommandResult::success);
    EXPECT_EQ(handlerCalls, 1);
    EXPECT_EQ(observedAction, 1);

    // Reload must not consume the fire cooldown.
    m_nextHit = server::Room::ShotHit{TARGET_ID, 25.0f};
    ASSERT_EQ(read(shootBytes(TARGET_ID, 25.0f), *m_sender), server::CommandResult::success);
    EXPECT_EQ(handlerCalls, 2);
}

TEST_F(GameplaySpecTest, OcclusionHandlerVetoesShotThroughWall)
{
    setUpRoom();
    setUpOpposingTeams();
    m_sender->getObject3D().setPosition({0.0f, 0.0f, 0.0f});
    m_target->getObject3D().setPosition({0.0f, 0.0f, -10.0f});

    auto room = server::RoomStorage::getRoomById(ROOM_ID);
    bool gateCalled = false;
    // A fake wall at z = -5. The shot handler still returns the target, but
    // the optional occlusion gate rejects the blocked path.
    room->setShotOcclusionHandler(
            [this, &gateCalled](server::Room&, uint64_t shooterId,
                                const Vector3f& origin, const Vector3f&,
                                uint64_t targetId)
            {
                gateCalled = true;
                EXPECT_EQ(shooterId, SENDER_ID);
                EXPECT_EQ(targetId, TARGET_ID);
                return !(origin.z > -5.0f &&
                         m_target->getObject3D().getPosition().z < -5.0f);
            });

    EXPECT_EQ(read(shootBytes(TARGET_ID, 25.0f), *m_sender),
              server::CommandResult::invalid_input);
    EXPECT_TRUE(gateCalled);
    EXPECT_FLOAT_EQ(room->getPlayerHealth(TARGET_ID), DEFAULT_HEALTH);

    // Moving the target in front of the wall makes the same aim legal.
    m_target->getObject3D().setPosition({0.0f, 0.0f, 0.0f});
    ASSERT_EQ(read(shootBytes(TARGET_ID, 25.0f), *m_sender),
              server::CommandResult::success);
    EXPECT_FLOAT_EQ(room->getPlayerHealth(TARGET_ID), DEFAULT_HEALTH - 25.0f);
}

// ---------------------------------------------------------------------------
// Gameplay limits (position, movement speed, shooting rate, damage, height)
// ---------------------------------------------------------------------------

TEST(GameplayLimitsDefaultsTest, MatchesDocumentedDefaults)
{
    const server::GameplayLimits limits;

    EXPECT_FLOAT_EQ(limits.getMaxHorizontalPosition(), nexilis::NEXILIS_MAX_POSITION);
    EXPECT_FLOAT_EQ(limits.getMaxMovementSpeed(), 100.0f);
    EXPECT_FLOAT_EQ(limits.getMaxShootingRate(), 10.0f);
    EXPECT_FLOAT_EQ(limits.getMaxDamagePerShot(), 35.0f);
    EXPECT_FLOAT_EQ(limits.getMinHeight(), 0.0f);
    EXPECT_FLOAT_EQ(limits.getMaxHeight(), 1000.0f);
}

TEST(GameplayLimitsClampTest, ClampsValuesIntoConfiguredRanges)
{
    server::GameplayLimits limits;
    limits.setMaxHorizontalPosition(50.0f);
    limits.setMinHeight(-10.0f);
    limits.setMaxHeight(20.0f);
    limits.setMaxMovementSpeed(5.0f);
    limits.setMaxDamagePerShot(7.0f);

    EXPECT_FLOAT_EQ(limits.clampHorizontal(100.0f), 50.0f);
    EXPECT_FLOAT_EQ(limits.clampHorizontal(-100.0f), -50.0f);
    EXPECT_FLOAT_EQ(limits.clampHorizontal(10.0f), 10.0f);
    EXPECT_FLOAT_EQ(limits.clampHeight(100.0f), 20.0f);
    EXPECT_FLOAT_EQ(limits.clampHeight(-100.0f), -10.0f);
    EXPECT_FLOAT_EQ(limits.clampSpeed(100.0f), 5.0f);
    EXPECT_FLOAT_EQ(limits.clampDamage(100.0f), 7.0f);
    EXPECT_FLOAT_EQ(limits.shotInterval().count(), 0.1f);
}

TEST_F(GameplaySpecTest, PositionRejectsOutOfBoundsWithoutBroadcast)
{
    setUpRoom();
    auto targetMessages = receivedMessages(*m_target);
    auto room = server::RoomStorage::getRoomById(ROOM_ID);
    int handlerCalls = 0;
    room->setPosition3DHandler([&](uint64_t, const Vector3f&, float)
                               {
                                   ++handlerCalls;
                                   return true; });

    for (const Vector3f position : {Vector3f{20000.0f, 0.0f, 0.0f},
                                    Vector3f{0.0f, -5.0f, 0.0f},
                                    Vector3f{0.0f, 0.0f, -20000.0f}})
        EXPECT_EQ(read(player3DPositionBytes(position), *m_sender),
                  server::CommandResult::invalid_input);

    auto serverPosition = m_sender->getObject3D().getPosition();
    EXPECT_FLOAT_EQ(serverPosition.x, 0.0f);
    EXPECT_FLOAT_EQ(serverPosition.y, 0.0f);
    EXPECT_FLOAT_EQ(serverPosition.z, 0.0f);
    EXPECT_EQ(handlerCalls, 0);
    EXPECT_TRUE(targetMessages.empty());
}

TEST_F(GameplaySpecTest, PositionAcceptsConfiguredBoundary)
{
    setUpRoom();
    command.getServerConfig().getGameplayLimits().setMaxHorizontalPosition(50.0f);
    command.getServerConfig().getGameplayLimits().setMinHeight(-10.0f);
    command.getServerConfig().getGameplayLimits().setMaxHeight(20.0f);
    auto targetMessages = receivedMessages(*m_target);
    auto room = server::RoomStorage::getRoomById(ROOM_ID);
    int handlerCalls = 0;
    room->setPosition3DHandler([&](uint64_t, const Vector3f& position, float)
                               {
                                   ++handlerCalls;
                                   EXPECT_FLOAT_EQ(position.x, 50.0f);
                                   EXPECT_FLOAT_EQ(position.y, 20.0f);
                                   EXPECT_FLOAT_EQ(position.z, -50.0f);
                                   return true; });

    ASSERT_EQ(read(player3DPositionBytes({100.0f, 100.0f, -100.0f}), *m_sender),
              server::CommandResult::invalid_input);
    EXPECT_EQ(handlerCalls, 0);
    EXPECT_TRUE(targetMessages.empty());
    ASSERT_EQ(read(player3DPositionBytes({50.0f, 20.0f, -50.0f}), *m_sender),
              server::CommandResult::success);

    auto serverPosition = m_sender->getObject3D().getPosition();
    EXPECT_FLOAT_EQ(serverPosition.x, 50.0f);
    EXPECT_FLOAT_EQ(serverPosition.y, 20.0f);
    EXPECT_FLOAT_EQ(serverPosition.z, -50.0f);
    EXPECT_EQ(handlerCalls, 1);
    ASSERT_EQ(targetMessages.size(), 1);
    EXPECT_DOUBLE_EQ(targetMessages[0].at("x").as_double(), 50.0);
}

TEST_F(GameplaySpecTest, PositionRejectsTeleportAfterInitialPlacement)
{
    setUpRoom();
    command.getServerConfig().getGameplayLimits().setMaxMovementSpeed(100.0f);
    auto targetMessages = receivedMessages(*m_target);
    auto room = server::RoomStorage::getRoomById(ROOM_ID);
    int handlerCalls = 0;
    room->setPosition3DHandler([&](uint64_t, const Vector3f&, float)
                               {
                                   ++handlerCalls;
                                   return true; });

    ASSERT_EQ(read(player3DPositionBytes({0.0f, 0.0f, 0.0f}), *m_sender),
              server::CommandResult::success);
    EXPECT_EQ(read(player3DPositionBytes({200.0f, 0.0f, 0.0f}), *m_sender),
              server::CommandResult::invalid_input);

    const auto serverPosition = m_sender->getObject3D().getPosition();
    EXPECT_FLOAT_EQ(serverPosition.x, 0.0f);
    EXPECT_FLOAT_EQ(serverPosition.y, 0.0f);
    EXPECT_FLOAT_EQ(serverPosition.z, 0.0f);
    // The application handler still sees the request; the library rejects the
    // impossible jump after the handler approves it.
    EXPECT_EQ(handlerCalls, 2);
    EXPECT_EQ(targetMessages.size(), 1);
}

TEST_F(GameplaySpecTest, PositionAcceptsMovementWithinSpeedBudget)
{
    setUpRoom();
    command.getServerConfig().getGameplayLimits().setMaxMovementSpeed(100.0f);
    auto room = server::RoomStorage::getRoomById(ROOM_ID);
    room->setPosition3DHandler([](uint64_t, const Vector3f&, float)
                               { return true; });

    ASSERT_EQ(read(player3DPositionBytes({0.0f, 0.0f, 0.0f}), *m_sender),
              server::CommandResult::success);
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    EXPECT_EQ(read(player3DPositionBytes({1.0f, 0.0f, 0.0f}), *m_sender),
              server::CommandResult::success);
    EXPECT_FLOAT_EQ(m_sender->getObject3D().getPosition().x, 1.0f);
}

TEST_F(GameplaySpecTest, PositionBudgetResetsOnSpawn)
{
    setUpRoom();
    auto room = server::RoomStorage::getRoomById(ROOM_ID);
    room->setPosition3DHandler([](uint64_t, const Vector3f&, float)
                               { return true; });

    ASSERT_EQ(read(player3DPositionBytes({0.0f, 0.0f, 0.0f}), *m_sender),
              server::CommandResult::success);
    EXPECT_EQ(read(player3DPositionBytes({200.0f, 0.0f, 0.0f}), *m_sender),
              server::CommandResult::invalid_input);
    room->spawnPlayer(SENDER_ID);
    EXPECT_EQ(read(player3DPositionBytes({200.0f, 0.0f, 0.0f}), *m_sender),
              server::CommandResult::success);
    EXPECT_FLOAT_EQ(m_sender->getObject3D().getPosition().x, 200.0f);
}

TEST_F(GameplaySpecTest, MovementClampsSpeedToLimit)
{
    setUpRoom();

    // 300 units/s exceeds the default 100 units/s cap, so the
    // displacement is capped at 100 * 0.1 = 10.
    ASSERT_EQ(read(player3DMovementBytes({300.0f, 0.0f, 0.0f}, 0.1f), *m_sender),
              server::CommandResult::success);
    auto serverPosition = m_sender->getObject3D().getPosition();
    EXPECT_NEAR(serverPosition.x, 10.0f, 0.01f);
    EXPECT_FLOAT_EQ(serverPosition.y, 0.0f);
    EXPECT_FLOAT_EQ(serverPosition.z, 0.0f);
}

TEST_F(GameplaySpecTest, MovementClampsResultingPositionToLimits)
{
    setUpRoom();
    command.getServerConfig().getGameplayLimits().setMaxHorizontalPosition(100.0f);

    m_sender->getObject3D().setPosition({90.0f, 500.0f, 0.0f});

    // A valid 0.25-second request at 1000 units/s would reach x = 340;
    // both the speed and resulting position are clamped.
    ASSERT_EQ(read(player3DMovementBytes({1000.0f, 0.0f, 0.0f}, 0.25f), *m_sender),
              server::CommandResult::success);

    auto serverPosition = m_sender->getObject3D().getPosition();
    EXPECT_NEAR(serverPosition.x, 100.0f, 0.01f);
}

TEST_F(GameplaySpecTest, Movement2DClampsResultingPositionToLimits)
{
    setUpRoom();
    command.getServerConfig().getGameplayLimits().setMaxHorizontalPosition(10.0f);
    command.getServerConfig().getGameplayLimits().setMaxMovementSpeed(1000.0f);

    m_sender->getObject2D().setPosition({9.0f, 0.0f});

    ASSERT_EQ(read(player2DMovementBytes({100.0f, 0.0f}, 0.1f), *m_sender),
              server::CommandResult::success);

    const auto serverPosition = m_sender->getObject2D().getPosition();
    EXPECT_FLOAT_EQ(serverPosition.x, 10.0f);
    EXPECT_FLOAT_EQ(serverPosition.y, 0.0f);
}

TEST_F(GameplaySpecTest, Movement3DPathHandlerRejectsBlockedMove)
{
    setUpRoom();
    auto targetMessages = receivedMessages(*m_target);
    auto room = server::RoomStorage::getRoomById(ROOM_ID);
    int handlerCalls = 0;
    room->setMovement3DPathHandler([&](uint64_t playerId, const Vector3f& from,
                                       const Vector3f& to)
                                   {
                                       EXPECT_EQ(playerId, SENDER_ID);
                                       EXPECT_FLOAT_EQ(from.x, 0.0f);
                                       EXPECT_FLOAT_EQ(to.x, 1.0f);
                                       ++handlerCalls;
                                       return false; });

    EXPECT_EQ(read(player3DMovementBytes({10.0f, 0.0f, 0.0f}, 0.1f), *m_sender),
              server::CommandResult::invalid_input);
    EXPECT_FLOAT_EQ(m_sender->getObject3D().getPosition().x, 0.0f);
    EXPECT_EQ(handlerCalls, 1);
    EXPECT_TRUE(targetMessages.empty());
}

TEST_F(GameplaySpecTest, Movement2DPathHandlerRejectsBlockedMove)
{
    setUpRoom();
    auto targetMessages = receivedMessages(*m_target);
    auto room = server::RoomStorage::getRoomById(ROOM_ID);
    int handlerCalls = 0;
    room->setMovement2DPathHandler([&](uint64_t playerId, const Vector2f& from,
                                       const Vector2f& to)
                                   {
                                       EXPECT_EQ(playerId, SENDER_ID);
                                       EXPECT_FLOAT_EQ(from.x, 0.0f);
                                       EXPECT_FLOAT_EQ(to.x, 5.0f);
                                       ++handlerCalls;
                                       return false; });

    EXPECT_EQ(read(player2DMovementBytes({5.0f, 0.0f}, 0.1f), *m_sender),
              server::CommandResult::invalid_input);
    EXPECT_FLOAT_EQ(m_sender->getObject2D().getPosition().x, 0.0f);
    EXPECT_EQ(handlerCalls, 1);
    EXPECT_TRUE(targetMessages.empty());
}

TEST_F(GameplaySpecTest, ShootRateLimitDropsFastFollowUpShot)
{
    setUpRoom();
    setUpOpposingTeams();
    command.getServerConfig().getGameplayLimits().setMaxShootingRate(1.0f);

    ASSERT_EQ(read(shootBytes(TARGET_ID, 25.0f), *m_sender), server::CommandResult::success);
    // The follow-up shot arrives inside the one second interval
    // and is dropped.
    EXPECT_EQ(read(shootBytes(TARGET_ID, 25.0f), *m_sender), server::CommandResult::invalid_input);

    auto room = server::RoomStorage::getRoomById(ROOM_ID);
    EXPECT_FLOAT_EQ(room->getPlayerHealth(TARGET_ID), DEFAULT_HEALTH - 25.0f);
}

TEST_F(GameplaySpecTest, ShootMissConsumesCooldown)
{
    setUpRoom();
    setUpOpposingTeams();
    command.getServerConfig().getGameplayLimits().setMaxShootingRate(1.0f);

    const auto missedShot = shootBytes(TARGET_ID, 25.0f);
    m_nextHit.reset();
    EXPECT_EQ(read(missedShot, *m_sender), server::CommandResult::success);
    EXPECT_EQ(read(shootBytes(TARGET_ID, 25.0f), *m_sender),
              server::CommandResult::invalid_input);
    EXPECT_FLOAT_EQ(server::RoomStorage::getRoomById(ROOM_ID)->getPlayerHealth(TARGET_ID),
                    DEFAULT_HEALTH);
}

TEST_F(GameplaySpecTest, ShootRateLimitAllowsShotAfterInterval)
{
    setUpRoom();
    setUpOpposingTeams();
    command.getServerConfig().getGameplayLimits().setMaxShootingRate(10.0f);

    ASSERT_EQ(read(shootBytes(TARGET_ID, 25.0f), *m_sender), server::CommandResult::success);
    std::this_thread::sleep_for(std::chrono::milliseconds(110));
    ASSERT_EQ(read(shootBytes(TARGET_ID, 25.0f), *m_sender), server::CommandResult::success);

    auto room = server::RoomStorage::getRoomById(ROOM_ID);
    EXPECT_FLOAT_EQ(room->getPlayerHealth(TARGET_ID), DEFAULT_HEALTH - 50.0f);
}

TEST(UserShotRateLimitTest, ConcurrentShotsReserveOnlyOneInterval)
{
    server::User user(SENDER_ID, "127.0.0.1");
    constexpr int shotCount = 8;
    const auto now = std::chrono::steady_clock::now();
    const auto interval = std::chrono::duration<float>(0.1f);
    std::atomic<bool> start{false};
    std::atomic<int> accepted{0};
    std::vector<std::thread> threads;
    for (int i = 0; i < shotCount; ++i)
    {
        threads.emplace_back([&]
                             {
                                 while (!start.load())
                                     std::this_thread::yield();
                                 if (user.acceptShot(now, interval))
                                     ++accepted; });
    }
    start.store(true);
    for (auto& thread : threads)
        thread.join();
    EXPECT_EQ(accepted.load(), 1);
}

// ---------------------------------------------------------------------------
// Game items
// ---------------------------------------------------------------------------

TEST_F(GameplaySpecTest, GameItemMutationsRequireRoomOptIn)
{
    setUpRoom();
    auto room = server::RoomStorage::getRoomById(ROOM_ID);
    ASSERT_FALSE(room->isClientGameItemCreationAllowed());
    room->addGameItem(GameItem(OBJECT_ID, "health", {1.0f, 2.0f, 3.0f},
                               {1.0f, 1.0f, 1.0f}, "ready", "items/health.png"));

    EXPECT_EQ(read(createGameItemBytes({1.0f, 2.0f, 3.0f}, {1.0f, 1.0f, 1.0f}), *m_sender),
              server::CommandResult::failure);
    EXPECT_EQ(read(gameItemActionBytes(RoomCommandType::GameItemAction::update, OBJECT_ID, "used"),
                   *m_sender),
              server::CommandResult::failure);
    EXPECT_EQ(read(gameItemActionBytes(RoomCommandType::GameItemAction::destroy, OBJECT_ID),
                   *m_sender),
              server::CommandResult::failure);
    ASSERT_EQ(room->getGameItems().size(), 1);
    EXPECT_EQ(room->getGameItems()[0].getStatus(), "ready");
}

TEST_F(GameplaySpecTest, GameItemMutationsRequirePerItemAuthorization)
{
    setUpRoom();
    auto room = server::RoomStorage::getRoomById(ROOM_ID);
    room->setClientGameItemCreationAllowed(true);
    room->addGameItem(GameItem(OBJECT_ID, "health", {1, 2, 3}, {1, 1, 1},
                               "ready", "items/health.png"));
    auto messages = receivedMessages(*m_target);
    const auto update = gameItemActionBytes(RoomCommandType::GameItemAction::update,
                                            OBJECT_ID, "used");
    const auto destroy = gameItemActionBytes(RoomCommandType::GameItemAction::destroy,
                                             OBJECT_ID);
    EXPECT_EQ(read(update, *m_sender), server::CommandResult::unauthorized);
    EXPECT_EQ(read(destroy, *m_sender), server::CommandResult::unauthorized);
    room->setGameItemMutationHandler(
            [](uint64_t playerId, uint64_t itemId, server::Room::GameItemMutation action,
               const std::string& status)
            {
                return playerId == SENDER_ID && itemId == OBJECT_ID &&
                       (action != server::Room::GameItemMutation::update || status == "used");
            });
    EXPECT_EQ(read(update, *m_target), server::CommandResult::unauthorized);
    EXPECT_EQ(read(destroy, *m_target), server::CommandResult::unauthorized);
    EXPECT_EQ(room->getGameItems()[0].getStatus(), "ready");
    EXPECT_TRUE(messages.empty());
    EXPECT_EQ(read(update, *m_sender), server::CommandResult::success);
    EXPECT_EQ(room->getGameItems()[0].getStatus(), "used");
    EXPECT_EQ(read(destroy, *m_sender), server::CommandResult::success);
    EXPECT_TRUE(room->getGameItems().empty());
}

TEST_F(GameplaySpecTest, GameItemPickupHandlerAuthorizesOnlyPickup)
{
    setUpRoom();
    auto room = server::RoomStorage::getRoomById(ROOM_ID);
    room->addGameItem(GameItem(OBJECT_ID, "health", {1.0f, 2.0f, 3.0f},
                               {1.0f, 1.0f, 1.0f}, "ready", "items/health.png"));
    room->setGameItemPickupHandler([](server::Room& currentRoom, uint64_t playerId,
                                      uint64_t itemId)
                                   {
                                       if (playerId != SENDER_ID || itemId != OBJECT_ID)
                                           return false;
                                       currentRoom.deleteGameItem(itemId);
                                       return true; });

    EXPECT_EQ(read(gameItemActionBytes(RoomCommandType::GameItemAction::update, OBJECT_ID, "used"),
                   *m_sender),
              server::CommandResult::failure);
    EXPECT_EQ(read(gameItemActionBytes(RoomCommandType::GameItemAction::update, OBJECT_ID,
                                       "picked_up"),
                   *m_target),
              server::CommandResult::failure);
    EXPECT_EQ(read(gameItemActionBytes(RoomCommandType::GameItemAction::update, OBJECT_ID,
                                       "picked_up"),
                   *m_sender),
              server::CommandResult::success);
    EXPECT_TRUE(room->getGameItems().empty());
}

TEST_F(GameplaySpecTest, GameItemOptInValidatesPayloadAndAllowsValidItem)
{
    setUpRoom();
    auto room = server::RoomStorage::getRoomById(ROOM_ID);
    allowClientGameItems();
    const Vector3f position{1.0f, 2.0f, 3.0f};
    const Vector3f dimensions{1.0f, 1.0f, 1.0f};
    const auto valid = createGameItemBytes(position, dimensions);

    auto truncated = valid;
    truncated.resize(3 + 20);
    EXPECT_EQ(read(truncated, *m_sender), server::CommandResult::invalid_input);
    EXPECT_EQ(read(createGameItemBytes({std::numeric_limits<float>::quiet_NaN(), 2.0f, 3.0f},
                                       dimensions),
                   *m_sender),
              server::CommandResult::invalid_input);
    EXPECT_EQ(read(createGameItemBytes(position, {-1.0f, 1.0f, 1.0f}), *m_sender),
              server::CommandResult::invalid_input);
    EXPECT_EQ(read(createGameItemBytes(position, dimensions, "health", "ready", "../secret"),
                   *m_sender),
              server::CommandResult::invalid_input);
    EXPECT_EQ(read(createGameItemBytes(position, dimensions, "health", "ready", "/tmp/file"),
                   *m_sender),
              server::CommandResult::invalid_input);
    EXPECT_EQ(read(createGameItemBytes(position, dimensions, "health", "ready", "items/"),
                   *m_sender),
              server::CommandResult::invalid_input);
    EXPECT_EQ(read(createGameItemBytes(position, dimensions, "health item"), *m_sender),
              server::CommandResult::invalid_input);
    EXPECT_EQ(read(createGameItemBytes(position, dimensions, "health", ""), *m_sender),
              server::CommandResult::invalid_input);
    EXPECT_TRUE(room->getGameItems().empty());

    ASSERT_EQ(read(valid, *m_sender), server::CommandResult::success);
    ASSERT_EQ(room->getGameItems().size(), 1);
    const uint64_t itemId = room->getGameItems()[0].getId();
    EXPECT_EQ(read(gameItemActionBytes(RoomCommandType::GameItemAction::update, itemId,
                                       std::string(33, 'x')),
                   *m_sender),
              server::CommandResult::invalid_input);
    EXPECT_EQ(read(gameItemActionBytes(RoomCommandType::GameItemAction::destroy, OBJECT_ID),
                   *m_sender),
              server::CommandResult::invalid_input);
    EXPECT_EQ(read(gameItemActionBytes(RoomCommandType::GameItemAction::update, itemId, "used"),
                   *m_sender),
              server::CommandResult::success);
    EXPECT_EQ(room->getGameItems()[0].getStatus(), "used");
    EXPECT_EQ(read(gameItemActionBytes(RoomCommandType::GameItemAction::destroy, itemId),
                   *m_sender),
              server::CommandResult::success);
    EXPECT_TRUE(room->getGameItems().empty());
}

// ---------------------------------------------------------------------------
// Team
// ---------------------------------------------------------------------------

TEST_F(GameplaySpecTest, SetTeamNotInRoomFails)
{
    EXPECT_EQ(read(setTeamBytes("Terrorist"), *m_sender), server::CommandResult::error);
}

TEST_F(GameplaySpecTest, SetTeamUnknownTeamFails)
{
    setUpRoom();
    EXPECT_EQ(read(setTeamBytes("Blue"), *m_sender), server::CommandResult::invalid_input);
}

TEST_F(GameplaySpecTest, SetTeamRoomNotFoundFails)
{
    m_sender->setRoomId(ROOM_ID);
    EXPECT_EQ(read(setTeamBytes("Terrorist"), *m_sender), server::CommandResult::failure);
}

TEST_F(GameplaySpecTest, SetTeamValidatesTeamValueAndStoresIt)
{
    setUpRoom();
    auto room = server::RoomStorage::getRoomById(ROOM_ID);
    room->setAvailableTeams({"Terrorist", "Counter Terrorist"});
    room->setTeamSelectionHandler([](uint64_t, const std::string&)
                                  { return true; });

    ASSERT_EQ(read(setTeamBytes("Terrorist"), *m_sender), server::CommandResult::success);
    EXPECT_EQ(room->getPlayerTeam(SENDER_ID), "Terrorist");

    ASSERT_EQ(read(setTeamBytes("Counter Terrorist"), *m_sender), server::CommandResult::success);
    EXPECT_EQ(room->getPlayerTeam(SENDER_ID), "Counter Terrorist");
}

TEST_F(GameplaySpecTest, SetTeamRequiresApplicationApproval)
{
    setUpRoom();
    auto room = server::RoomStorage::getRoomById(ROOM_ID);
    room->setAvailableTeams({"Terrorist", "Counter Terrorist"});

    EXPECT_EQ(read(setTeamBytes("Terrorist"), *m_sender), server::CommandResult::invalid_input);
    EXPECT_EQ(room->getPlayerTeam(SENDER_ID), "");

    room->setTeamSelectionHandler([](uint64_t, const std::string&)
                                  { return false; });
    EXPECT_EQ(read(setTeamBytes("Terrorist"), *m_sender), server::CommandResult::invalid_input);
    EXPECT_EQ(room->getPlayerTeam(SENDER_ID), "");

    room->setTeamSelectionHandler([](uint64_t playerId, const std::string&)
                                  { return playerId == SENDER_ID; });
    EXPECT_EQ(read(setTeamBytes("Terrorist"), *m_sender), server::CommandResult::success);
    EXPECT_EQ(room->getPlayerTeam(SENDER_ID), "Terrorist");
    EXPECT_EQ(read(setTeamBytes("Counter Terrorist"), *m_target),
              server::CommandResult::invalid_input);
    EXPECT_EQ(room->getPlayerTeam(TARGET_ID), "");
}

TEST_F(GameplaySpecTest, SetTeamUsesServerConfiguredNamesAndRequestedTeamPolicy)
{
    setUpRoom();
    auto room = server::RoomStorage::getRoomById(ROOM_ID);
    room->setTeamSelectionHandler([](uint64_t, const std::string&)
                                  { return true; });

    // A callback alone cannot enable names the server has not configured.
    EXPECT_EQ(read(setTeamBytes("Red"), *m_sender), server::CommandResult::invalid_input);
    room->setAvailableTeams({"Red", "Blue", "Green"});
    EXPECT_EQ(room->getAvailableTeams().size(), 3);
    ASSERT_EQ(read(setTeamBytes("Green"), *m_sender), server::CommandResult::success);
    EXPECT_EQ(room->getPlayerTeam(SENDER_ID), "Green");
    EXPECT_EQ(read(setTeamBytes("Terrorist"), *m_sender),
              server::CommandResult::invalid_input);
    EXPECT_EQ(room->getPlayerTeam(SENDER_ID), "Green");

    room->setTeamSelectionHandler([](uint64_t, const std::string& requestedTeam)
                                  { return requestedTeam == "Blue"; });
    EXPECT_EQ(read(setTeamBytes("Red"), *m_sender), server::CommandResult::invalid_input);
    EXPECT_EQ(room->getPlayerTeam(SENDER_ID), "Green");
    ASSERT_EQ(read(setTeamBytes("Blue"), *m_sender), server::CommandResult::success);
    EXPECT_EQ(room->getPlayerTeam(SENDER_ID), "Blue");
}

TEST(RoomStateTest, ConcurrentTeamSelectionsRespectServerCapacityPolicy)
{
    server::Room room(RoomData(1, "state_room", ROOM_ID));
    room.joinRoom(SENDER_ID);
    room.joinRoom(TARGET_ID);
    room.setAvailableTeams({"Green"});
    room.setTeamSelectionHandler([&room](uint64_t, const std::string&)
                                 {
                                     // A slow policy read makes overlapping approvals observable.
                                     std::this_thread::sleep_for(std::chrono::milliseconds(20));
                                     return room.getPlayerTeam(SENDER_ID) != "Green" &&
                                            room.getPlayerTeam(TARGET_ID) != "Green"; });

    std::atomic<bool> start{false};
    bool senderAccepted = false;
    bool targetAccepted = false;
    std::thread sender([&]
                       {
                           while (!start.load())
                               std::this_thread::yield();
                           senderAccepted = room.trySelectTeam(SENDER_ID, "Green"); });
    std::thread target([&]
                       {
                           while (!start.load())
                               std::this_thread::yield();
                           targetAccepted = room.trySelectTeam(TARGET_ID, "Green"); });
    start = true;
    sender.join();
    target.join();

    EXPECT_NE(senderAccepted, targetAccepted);
    EXPECT_EQ((room.getPlayerTeam(SENDER_ID) == "Green") +
                      (room.getPlayerTeam(TARGET_ID) == "Green"),
              1);
}

TEST_F(GameplaySpecTest, AvailableTeamsRejectInvalidNames)
{
    setUpRoom();
    auto room = server::RoomStorage::getRoomById(ROOM_ID);
    room->setAvailableTeams({"Red", "Blue"});
    EXPECT_THROW(room->setAvailableTeams({"Red", "Red"}), std::invalid_argument);
    EXPECT_THROW(room->setAvailableTeams({""}), std::invalid_argument);
    EXPECT_THROW(room->setAvailableTeams({std::string(65, 'x')}), std::invalid_argument);
    EXPECT_THROW(room->setAvailableTeams({std::string("Red\0Blue", 8)}),
                 std::invalid_argument);
    EXPECT_EQ(room->getAvailableTeams(), (std::vector<std::string>{"Red", "Blue"}));
}

TEST_F(GameplaySpecTest, RoomInfoAdvertisesConfiguredTeams)
{
    setUpRoom();
    auto room = server::RoomStorage::getRoomById(ROOM_ID);
    room->setAvailableTeams({"Red", "Blue", "Green"});
    auto info = server::ServerJson::getRoomData();
    const auto& teams = info.at("rooms").as_array().front().as_object().at("available_teams").as_array();
    ASSERT_EQ(teams.size(), 3);
    EXPECT_EQ(teams[0].as_string(), "Red");
    EXPECT_EQ(teams[1].as_string(), "Blue");
    EXPECT_EQ(teams[2].as_string(), "Green");
}

TEST(TeamDiscoveryTest, ClientReadsServerAdvertisedTeams)
{
    client::ClientAPI api(client::ClientConfig{});
    auto message = infoRoomsMessage();
    auto& room = message["rooms"].as_array().front().as_object();
    room["available_teams"] = boost::json::array{"Red", "Blue", "Green"};
    ASSERT_EQ(readClientMessage(api, message), client::ReadResult::success);
    const auto cached = api.getRoom(ROOM_ID);
    ASSERT_NE(cached, nullptr);
    EXPECT_EQ(cached->getAvailableTeams(),
              (std::vector<std::string>{"Red", "Blue", "Green"}));
}

TEST_F(GameplaySpecTest, SetTeamAnnouncesLeaderboardToRoomAndSeedsJoiner)
{
    setUpRoom();
    auto configuredRoom = server::RoomStorage::getRoomById(ROOM_ID);
    configuredRoom->setAvailableTeams({"Terrorist", "Counter Terrorist"});
    configuredRoom->setTeamSelectionHandler(
            [](uint64_t, const std::string&)
            { return true; });
    m_sender->setUsername("shooters");

    auto senderMessages = receivedMessages(*m_sender);
    auto targetMessages = receivedMessages(*m_target);

    ASSERT_EQ(read(setTeamBytes("Terrorist"), *m_sender), server::CommandResult::success);

    auto room = server::RoomStorage::getRoomById(ROOM_ID);
    EXPECT_EQ(room->getPlayerTeam(SENDER_ID), "Terrorist");

    // The joining player receives the room broadcast plus the seed of every
    // member's stats (the room broadcast payload first).
    ASSERT_EQ(senderMessages.size(), 2);

    const auto& broadcast = senderMessages[0];
    EXPECT_EQ(broadcast.at("command").as_string(), "room");
    EXPECT_EQ(broadcast.at("type").as_string(), "player_3D");
    EXPECT_EQ(broadcast.at("action").as_string(), "leaderboard");
    EXPECT_EQ(Util::toUint64(broadcast.at("callback")), 0);
    const auto& broadcastEntries = broadcast.at("entries").as_array();
    ASSERT_EQ(broadcastEntries.size(), 1);
    EXPECT_EQ(Util::toUint64(broadcastEntries[0].at("id")), SENDER_ID);
    EXPECT_EQ(broadcastEntries[0].at("username").as_string(), "shooters");
    EXPECT_EQ(broadcastEntries[0].at("team").as_string(), "Terrorist");
    EXPECT_EQ(Util::toUint64(broadcastEntries[0].at("kills")), 0);
    EXPECT_EQ(Util::toUint64(broadcastEntries[0].at("deaths")), 0);

    // The seed carries the joining player's entry and the other member's.
    const auto& seed = senderMessages[1];
    EXPECT_EQ(seed.at("action").as_string(), "leaderboard");
    EXPECT_EQ(Util::toUint64(seed.at("callback")), MESSAGE_ID);
    const auto& seedEntries = seed.at("entries").as_array();
    ASSERT_EQ(seedEntries.size(), 2);
    EXPECT_EQ(Util::toUint64(seedEntries[0].at("id")), SENDER_ID);
    EXPECT_EQ(seedEntries[0].at("team").as_string(), "Terrorist");
    EXPECT_EQ(Util::toUint64(seedEntries[1].at("id")), TARGET_ID);
    EXPECT_EQ(seedEntries[1].at("team").as_string(), "");

    // The other member only receives the broadcast of the joining player's stats.
    ASSERT_EQ(targetMessages.size(), 1);
    EXPECT_EQ(targetMessages[0].at("action").as_string(), "leaderboard");
    EXPECT_EQ(targetMessages[0].at("entries").as_array().size(), 1);
}

// ---------------------------------------------------------------------------
// Leaderboard helpers (server side)
// ---------------------------------------------------------------------------

TEST_F(GameplaySpecTest, PlayerStatsEntriesBuildsFullRows)
{
    setUpRoom();
    m_sender->setUsername("shooters");
    m_target->setUsername("victims");

    auto room = server::RoomStorage::getRoomById(ROOM_ID);
    room->setPlayerTeam(SENDER_ID, "Terrorist");
    room->recordKill(SENDER_ID, TARGET_ID);
    room->recordKill(SENDER_ID, TARGET_ID);

    auto entries = server::Command::playerStatsEntries(*room, {SENDER_ID, TARGET_ID});
    ASSERT_EQ(entries.size(), 2);

    const auto& killer = entries[0].as_object();
    EXPECT_EQ(Util::toUint64(killer.at("id")), SENDER_ID);
    EXPECT_EQ(killer.at("username").as_string(), "shooters");
    EXPECT_EQ(killer.at("team").as_string(), "Terrorist");
    EXPECT_EQ(Util::toUint64(killer.at("kills")), 2);
    EXPECT_EQ(Util::toUint64(killer.at("deaths")), 0);

    const auto& victim = entries[1].as_object();
    EXPECT_EQ(Util::toUint64(victim.at("id")), TARGET_ID);
    EXPECT_EQ(victim.at("username").as_string(), "victims");
    EXPECT_EQ(victim.at("team").as_string(), "");
    EXPECT_EQ(Util::toUint64(victim.at("kills")), 0);
    EXPECT_EQ(Util::toUint64(victim.at("deaths")), 2);
}

TEST_F(GameplaySpecTest, CreateRoomLeaderboardCommandWrapsEntries)
{
    setUpRoom();

    boost::json::array entries;
    boost::json::object row;
    row["id"] = TARGET_ID;
    row["username"] = "victims";
    row["team"] = "Terrorist";
    row["kills"] = 1;
    row["deaths"] = 3;
    entries.emplace_back(std::move(row));

    auto payload = server::Command::createRoomLeaderboardCommand(ROOM_ID, *m_sender, entries, MESSAGE_ID);
    const auto json = parseMessage(payload);

    EXPECT_EQ(json.at("command").as_string(), "room");
    EXPECT_EQ(json.at("type").as_string(), "player_3D");
    EXPECT_EQ(json.at("action").as_string(), "leaderboard");
    EXPECT_EQ(Util::toUint64(json.at("callback")), MESSAGE_ID);
    EXPECT_EQ(Util::toUint64(json.at("room_id")), ROOM_ID);
    EXPECT_EQ(Util::toUint64(json.at("client_id")), SENDER_ID);

    const auto& wireEntries = json.at("entries").as_array();
    ASSERT_EQ(wireEntries.size(), 1);
    EXPECT_EQ(Util::toUint64(wireEntries[0].at("id")), TARGET_ID);
    EXPECT_EQ(wireEntries[0].at("team").as_string(), "Terrorist");
}

// ---------------------------------------------------------------------------
// Kill -> respawn / leaderboard flows
// ---------------------------------------------------------------------------

TEST_F(GameplaySpecTest, RespawnFlowAllowsTargetToBeDamagedAgain)
{
    setUpRoom();
    setUpOpposingTeams();

    // Application respawn policy: a killed player is revived at full health
    // (the shoot command itself only raises the death event).
    server::RoomStorage::getRoomById(ROOM_ID)->setDeathHandler(
            [](server::Room& room, uint64_t killerId, uint64_t victimId)
            {
                room.recordKill(killerId, victimId);
                room.resetPlayerHealth(victimId);
            });

    // One shot is capped at 35 damage, so the target has to be weakened first
    // for a single shot to be lethal.
    setTargetHealth(30.0f);

    ASSERT_EQ(read(shootBytes(TARGET_ID, 30.0f), *m_sender), server::CommandResult::success);

    auto room = server::RoomStorage::getRoomById(ROOM_ID);
    // The handler respawned the victim immediately, so health is back to full.
    EXPECT_FLOAT_EQ(room->getPlayerHealth(TARGET_ID), DEFAULT_HEALTH);
    EXPECT_EQ(room->getPlayerKills(SENDER_ID), 1);
    EXPECT_EQ(room->getPlayerDeaths(TARGET_ID), 1);

    // A follow-up shot now wounds the respawned target normally.
    ASSERT_EQ(read(shootBytes(TARGET_ID, 30.0f), *m_sender), server::CommandResult::success);
    EXPECT_FLOAT_EQ(room->getPlayerHealth(TARGET_ID), DEFAULT_HEALTH - 30.0f);
    EXPECT_EQ(room->getPlayerKills(SENDER_ID), 1);
    EXPECT_EQ(room->getPlayerDeaths(TARGET_ID), 1);
}

TEST_F(GameplaySpecTest, KillBroadcastsLeaderboardDeltaAndRespawnAction)
{
    setUpRoom();
    setUpOpposingTeams();
    m_sender->setUsername("shooters");
    m_target->setUsername("victims");

    auto senderMessages = receivedMessages(*m_sender);
    auto targetMessages = receivedMessages(*m_target);

    // The application death handler records the kill, announces the killer +
    // victim leaderboard delta to the room, and tells everyone where the victim
    // respawns (exercising the leaderboard helpers end to end).
    server::RoomStorage::getRoomById(ROOM_ID)->setDeathHandler(
            [this](server::Room& room, uint64_t killerId, uint64_t victimId)
            {
                room.recordKill(killerId, victimId);

                auto entries = server::Command::playerStatsEntries(room, {killerId, victimId});
                auto leaderboard = server::Command::createRoomLeaderboardCommand(
                        room.getId(), *m_sender, std::move(entries), 0);
                room.broadcastToAll(leaderboard);

                nx_data respawnData{static_cast<uint8_t>(CommandType::room),
                                    static_cast<uint8_t>(RoomCommandType::Root::player_3D),
                                    static_cast<uint8_t>(RoomCommandType::PlayerType::respawn)};
                std::map<std::string, boost::json::value> respawnParams{
                        {"target_id", boost::json::value(victimId)},
                        {"x", boost::json::value(0.0)},
                        {"y", boost::json::value(0.0)},
                        {"z", boost::json::value(0.0)}};
                room.broadcastToAll(server::Command::createRoomCommand(
                        room.getId(), *m_sender, respawnData, respawnParams, 0));
            });

    // One shot is capped at 35 damage, so weaken the target to a single legal
    // shot's worth of health before the killing blow.
    setTargetHealth(30.0f);

    ASSERT_EQ(read(shootBytes(TARGET_ID, 30.0f), *m_sender), server::CommandResult::success);

    // Every room member receives the hit broadcast, the leaderboard delta and
    // the respawn announcement.
    auto checkMessages = [](const std::vector<boost::json::object>& messages)
    {
        ASSERT_EQ(messages.size(), 3);
        EXPECT_EQ(messages[0].at("action").as_string(), "shoot");

        const auto& board = messages[1];
        EXPECT_EQ(board.at("action").as_string(), "leaderboard");
        const auto& boardEntries = board.at("entries").as_array();
        ASSERT_EQ(boardEntries.size(), 2);
        EXPECT_EQ(Util::toUint64(boardEntries[0].at("id")), SENDER_ID);
        EXPECT_EQ(Util::toUint64(boardEntries[0].at("kills")), 1);
        EXPECT_EQ(Util::toUint64(boardEntries[0].at("deaths")), 0);
        EXPECT_EQ(Util::toUint64(boardEntries[1].at("id")), TARGET_ID);
        EXPECT_EQ(Util::toUint64(boardEntries[1].at("kills")), 0);
        EXPECT_EQ(Util::toUint64(boardEntries[1].at("deaths")), 1);

        const auto& respawn = messages[2];
        EXPECT_EQ(respawn.at("action").as_string(), "respawn");
        EXPECT_EQ(Util::toUint64(respawn.at("target_id")), TARGET_ID);
    };
    checkMessages(senderMessages);
    checkMessages(targetMessages);
}

// ---------------------------------------------------------------------------
// Room state primitives
// ---------------------------------------------------------------------------

TEST(RoomStateTest, DamageClampsToZeroAndIgnoresDeadTarget)
{
    server::Room room(RoomData(1, "state_room", ROOM_ID));

    EXPECT_FALSE(room.damagePlayer(TARGET_ID, 30.0f));
    EXPECT_FLOAT_EQ(room.getPlayerHealth(TARGET_ID), 70.0f);

    // This hit brings the target from alive to dead.
    EXPECT_TRUE(room.damagePlayer(TARGET_ID, 70.0f));
    EXPECT_FLOAT_EQ(room.getPlayerHealth(TARGET_ID), 0.0f);

    // Dead players absorb no further damage and never re-trigger a death.
    EXPECT_FALSE(room.damagePlayer(TARGET_ID, 50.0f));
    EXPECT_FLOAT_EQ(room.getPlayerHealth(TARGET_ID), 0.0f);
}

TEST(RoomStateTest, ResetHealthRestoresDefault)
{
    server::Room room(RoomData(1, "state_room", ROOM_ID));

    ASSERT_TRUE(room.damagePlayer(TARGET_ID, DEFAULT_HEALTH));
    EXPECT_FLOAT_EQ(room.getPlayerHealth(TARGET_ID), 0.0f);

    room.resetPlayerHealth(TARGET_ID);
    EXPECT_FLOAT_EQ(room.getPlayerHealth(TARGET_ID), DEFAULT_HEALTH);
}

TEST(RoomStateTest, RecordKillUpdatesKillerAndVictimStats)
{
    server::Room room(RoomData(1, "state_room", ROOM_ID));

    room.recordKill(SENDER_ID, TARGET_ID);
    room.recordKill(SENDER_ID, TARGET_ID);

    EXPECT_EQ(room.getPlayerKills(SENDER_ID), 2);
    EXPECT_EQ(room.getPlayerDeaths(TARGET_ID), 2);
    EXPECT_EQ(room.getPlayerKills(TARGET_ID), 0);
    EXPECT_EQ(room.getPlayerDeaths(SENDER_ID), 0);
}

TEST(RoomStateTest, ResetPlayerStatsStartsANewMatch)
{
    server::Room room(RoomData(1, "state_room", ROOM_ID));
    room.recordKill(SENDER_ID, TARGET_ID);
    room.damagePlayer(TARGET_ID, 25.0f);
    room.setPlayerTeam(SENDER_ID, "Terrorist");

    room.resetPlayerStats();

    EXPECT_EQ(room.getPlayerKills(SENDER_ID), 0);
    EXPECT_EQ(room.getPlayerDeaths(TARGET_ID), 0);
    EXPECT_FLOAT_EQ(room.getPlayerHealth(TARGET_ID), 75.0f);
    EXPECT_EQ(room.getPlayerTeam(SENDER_ID), "Terrorist");
}

TEST(RoomStateTest, TeamsAreEmptyByDefaultAndStoredOnSet)
{
    server::Room room(RoomData(1, "state_room", ROOM_ID));

    EXPECT_EQ(room.getPlayerTeam(SENDER_ID), "");

    room.setPlayerTeam(SENDER_ID, "Counter Terrorist");
    EXPECT_EQ(room.getPlayerTeam(SENDER_ID), "Counter Terrorist");
}

TEST(RoomStateTest, DeathHandlerRunsOnPlayerDeath)
{
    server::Room room(RoomData(1, "state_room", ROOM_ID));

    std::vector<std::pair<uint64_t, uint64_t>> deaths;
    room.setDeathHandler([&deaths](server::Room&, uint64_t killerId, uint64_t victimId)
                         { deaths.emplace_back(killerId, victimId); });

    room.onPlayerDied(SENDER_ID, TARGET_ID);
    ASSERT_EQ(deaths.size(), 1);
    EXPECT_EQ(deaths[0].first, SENDER_ID);
    EXPECT_EQ(deaths[0].second, TARGET_ID);
}

// ---------------------------------------------------------------------------
// Moving objects (server side)
// ---------------------------------------------------------------------------

TEST_F(GameplaySpecTest, MovingObjectCreationRequiresMotionPolicyBeforeStorageOrBroadcast)
{
    setUpRoom();
    allowClientObjects();
    auto room = server::RoomStorage::getRoomById(ROOM_ID);
    room->setMovingObject2DCreationHandler({});
    room->setMovingObject3DCreationHandler({});
    auto targetMessages = receivedMessages(*m_target);

    EXPECT_EQ(read(createMoving2DBytes({1.0f, 2.0f}, {1.0f, 1.0f},
                                       {1.0f, 0.0f}, 0.1f, MovementType::linear, ""),
                   *m_sender),
              server::CommandResult::unauthorized);
    EXPECT_EQ(read(createMoving3DBytes({1.0f, 2.0f, 3.0f}, {1.0f, 1.0f, 1.0f},
                                       {1.0f, 0.0f, 0.0f}, 0.1f, MovementType::linear, ""),
                   *m_sender),
              server::CommandResult::unauthorized);
    EXPECT_TRUE(room->getObjects2D().empty());
    EXPECT_TRUE(room->getObjects3D().empty());
    EXPECT_TRUE(targetMessages.empty());
}

TEST_F(GameplaySpecTest, MovingObjectPolicyCanRejectMotionBeforeStorageOrBroadcast)
{
    setUpRoom();
    allowClientObjects();
    auto room = server::RoomStorage::getRoomById(ROOM_ID);
    command.getServerConfig().getGameplayLimits().setMaxHorizontalPosition(50.0f);
    auto targetMessages = receivedMessages(*m_target);
    int checked2D = 0;
    int checked3D = 0;
    room->setMovingObject2DCreationHandler(
            [&](uint64_t playerId, const Vector2f& start, const Vector2f&,
                const std::string&, const Vector2f& displacement, float duration,
                MovementType type, const Vector2f& destination)
            {
                ++checked2D;
                EXPECT_EQ(playerId, SENDER_ID);
                EXPECT_FLOAT_EQ(start.x, 1.0f);
                EXPECT_FLOAT_EQ(displacement.x, 100.0f);
                EXPECT_FLOAT_EQ(duration, 0.25f);
                EXPECT_EQ(type, MovementType::linear);
                EXPECT_FLOAT_EQ(destination.x, 50.0f);
                return false;
            });
    room->setMovingObject3DCreationHandler(
            [&](uint64_t playerId, const Vector3f& start, const Vector3f&,
                const std::string&, const Vector3f& displacement, float duration,
                MovementType type, const Vector3f& destination)
            {
                ++checked3D;
                EXPECT_EQ(playerId, SENDER_ID);
                EXPECT_FLOAT_EQ(start.x, 1.0f);
                EXPECT_FLOAT_EQ(displacement.x, 100.0f);
                EXPECT_FLOAT_EQ(duration, 0.25f);
                EXPECT_EQ(type, MovementType::eased);
                EXPECT_FLOAT_EQ(destination.x, 50.0f);
                return false;
            });

    EXPECT_EQ(read(createMoving2DBytes({1.0f, 2.0f}, {1.0f, 1.0f},
                                       {100.0f, 0.0f}, 0.25f, MovementType::linear, ""),
                   *m_sender),
              server::CommandResult::unauthorized);
    EXPECT_EQ(read(createMoving3DBytes({1.0f, 2.0f, 3.0f}, {1.0f, 1.0f, 1.0f},
                                       {100.0f, 0.0f, 0.0f}, 0.25f, MovementType::eased, ""),
                   *m_sender),
              server::CommandResult::unauthorized);
    EXPECT_EQ(checked2D, 1);
    EXPECT_EQ(checked3D, 1);
    EXPECT_TRUE(room->getObjects2D().empty());
    EXPECT_TRUE(room->getObjects3D().empty());
    EXPECT_TRUE(targetMessages.empty());
}

TEST_F(GameplaySpecTest, CreateMovingObject2DAddsObjectAndBroadcastsCreate)
{
    setUpRoom();
    allowClientObjects();
    auto targetMessages = receivedMessages(*m_target);

    const Vector2f start(10.0f, 20.0f);
    const Vector2f dims(2.0f, 3.0f);
    auto bytes = createMoving2DBytes(start, dims, Vector2f(1.0f, 0.0f), 0.001f,
                                     MovementType::eased, "sprites/ball.png");
    ASSERT_EQ(read(bytes, *m_sender), server::CommandResult::success);

    auto room = server::RoomStorage::getRoomById(ROOM_ID);
    ASSERT_EQ(room->getObjects2D().size(), 1);
    const auto& object = room->getObjects2D()[0];
    EXPECT_FLOAT_EQ(object.getPosition().x, start.x + 1.0f);
    EXPECT_FLOAT_EQ(object.getPosition().y, start.y);
    EXPECT_FLOAT_EQ(object.getDimensions().x, dims.x);
    EXPECT_FLOAT_EQ(object.getDimensions().y, dims.y);
    EXPECT_EQ(object.getFilepath(), "sprites/ball.png");

    ASSERT_EQ(targetMessages.size(), 2);
    const auto& msg = targetMessages[0];
    EXPECT_EQ(msg.at("command").as_string(), "room");
    EXPECT_EQ(msg.at("type").as_string(), "object_2D");
    EXPECT_EQ(msg.at("action").as_string(), "create_moving");
    EXPECT_EQ(msg.at("createMovingType").as_string(), "create");
    EXPECT_EQ(Util::toUint64(msg.at("id")), object.getId());
    EXPECT_DOUBLE_EQ(msg.at("x").as_double(), start.x);
    EXPECT_DOUBLE_EQ(msg.at("y").as_double(), start.y);
    EXPECT_DOUBLE_EQ(msg.at("width").as_double(), dims.x);
    EXPECT_DOUBLE_EQ(msg.at("height").as_double(), dims.y);
    EXPECT_EQ(msg.at("filepath").as_string(), "sprites/ball.png");
    EXPECT_EQ(Util::toUint64(msg.at("room_id")), ROOM_ID);
    EXPECT_EQ(Util::toUint64(msg.at("client_id")), SENDER_ID);
    EXPECT_EQ(Util::toUint64(msg.at("callback")), MESSAGE_ID);

    EXPECT_EQ(targetMessages[1].at("createMovingType").as_string(), "update");
    EXPECT_DOUBLE_EQ(targetMessages[1].at("x").as_double(), start.x + 1.0);
    // TearDown can immediately release the room and clients.
}

TEST_F(GameplaySpecTest, CreateMovingObject3DAddsObjectAndBroadcastsCreate)
{
    setUpRoom();
    allowClientObjects();
    auto targetMessages = receivedMessages(*m_target);

    const Vector3f start(1.0f, 2.0f, 3.0f);
    const Vector3f dims(4.0f, 5.0f, 6.0f);
    auto bytes = createMoving3DBytes(start, dims, Vector3f(1.0f, 0.0f, 0.0f), 0.001f,
                                     MovementType::linear, "models/crate.obj");
    ASSERT_EQ(read(bytes, *m_sender), server::CommandResult::success);

    auto room = server::RoomStorage::getRoomById(ROOM_ID);
    ASSERT_EQ(room->getObjects3D().size(), 1);
    const auto& object = room->getObjects3D()[0];
    EXPECT_FLOAT_EQ(object.getPosition().x, start.x + 1.0f);
    EXPECT_FLOAT_EQ(object.getPosition().y, start.y);
    EXPECT_FLOAT_EQ(object.getPosition().z, start.z);
    EXPECT_FLOAT_EQ(object.getDimensions().x, dims.x);
    EXPECT_FLOAT_EQ(object.getDimensions().y, dims.y);
    EXPECT_FLOAT_EQ(object.getDimensions().z, dims.z);
    EXPECT_EQ(object.getFilepath(), "models/crate.obj");

    ASSERT_EQ(targetMessages.size(), 2);
    const auto& msg = targetMessages[0];
    EXPECT_EQ(msg.at("type").as_string(), "object_3D");
    EXPECT_EQ(msg.at("action").as_string(), "create_moving");
    EXPECT_EQ(msg.at("createMovingType").as_string(), "create");
    EXPECT_EQ(Util::toUint64(msg.at("id")), object.getId());
    EXPECT_DOUBLE_EQ(msg.at("x").as_double(), start.x);
    EXPECT_DOUBLE_EQ(msg.at("y").as_double(), start.y);
    EXPECT_DOUBLE_EQ(msg.at("z").as_double(), start.z);
    EXPECT_DOUBLE_EQ(msg.at("w").as_double(), dims.x);
    EXPECT_DOUBLE_EQ(msg.at("h").as_double(), dims.y);
    EXPECT_DOUBLE_EQ(msg.at("d").as_double(), dims.z);

    EXPECT_EQ(targetMessages[1].at("createMovingType").as_string(), "update");
    EXPECT_DOUBLE_EQ(targetMessages[1].at("x").as_double(), start.x + 1.0);
}

TEST_F(GameplaySpecTest, CreateMovingObject3DClampsFinalPosition)
{
    setUpRoom();
    allowClientObjects();
    auto targetMessages = receivedMessages(*m_target);
    command.getServerConfig().getGameplayLimits().setMaxHorizontalPosition(50.0f);
    command.getServerConfig().getGameplayLimits().setMaxHeight(20.0f);
    auto bytes = createMoving3DBytes({1.0f, 2.0f, 3.0f}, {1.0f, 1.0f, 1.0f},
                                     {100.0f, 100.0f, -100.0f}, 0.25f,
                                     MovementType::eased, "");
    ASSERT_EQ(read(bytes, *m_sender), server::CommandResult::success);
    const auto position = server::RoomStorage::getRoomById(ROOM_ID)->getObjects3D()[0].getPosition();
    EXPECT_FLOAT_EQ(position.x, 50.0f);
    EXPECT_FLOAT_EQ(position.y, 20.0f);
    EXPECT_FLOAT_EQ(position.z, -50.0f);
    ASSERT_EQ(targetMessages.size(), 2);
    EXPECT_DOUBLE_EQ(targetMessages.back().at("x").as_double(), position.x);
    EXPECT_DOUBLE_EQ(targetMessages.back().at("y").as_double(), position.y);
    EXPECT_DOUBLE_EQ(targetMessages.back().at("z").as_double(), position.z);
}

TEST_F(GameplaySpecTest, CreateMovingLinearObjectCompletesDuringDispatch)
{
    setUpRoom();
    allowClientObjects();
    auto targetMessages = receivedMessages(*m_target);

    const float delta = 0.25f;
    auto bytes = createMoving2DBytes(Vector2f(0.0f, 0.0f), Vector2f(1.0f, 1.0f),
                                     Vector2f(10.0f, 0.0f), delta, MovementType::linear, "");
    ASSERT_EQ(read(bytes, *m_sender), server::CommandResult::success);

    auto room = server::RoomStorage::getRoomById(ROOM_ID);
    ASSERT_EQ(room->getObjects2D().size(), 1);
    auto position = room->getObjects2D()[0].getPosition();

    EXPECT_FLOAT_EQ(position.x, 10.0f);
    EXPECT_FLOAT_EQ(position.y, 0.0f);

    // The final update is delivered before dispatch returns.
    bool foundUpdate = false;
    for (const auto& msg : targetMessages)
    {
        if (msg.at("createMovingType").as_string() == "update")
        {
            foundUpdate = true;
            EXPECT_TRUE(msg.contains("id"));
            EXPECT_GT(msg.at("x").as_double(), 0.0);
            break;
        }
    }
    EXPECT_TRUE(foundUpdate);
}

// ---------------------------------------------------------------------------
// Player & object commands (server side)
// ---------------------------------------------------------------------------

TEST_F(GameplaySpecTest, Player3DPositionNotInRoomFails)
{
    // The player has not joined any room (room id stays 0).
    EXPECT_EQ(read(player3DPositionBytes({1.0f, 2.0f, 3.0f}), *m_sender), server::CommandResult::error);
}

TEST_F(GameplaySpecTest, Player3DPositionRequiresServerApproval)
{
    setUpRoom();
    auto room = server::RoomStorage::getRoomById(ROOM_ID);
    auto targetMessages = receivedMessages(*m_target);
    room->setPosition3DHandler({});

    EXPECT_EQ(read(player3DPositionBytes({10.0f, 0.0f, 0.0f}), *m_sender),
              server::CommandResult::unauthorized);
    room->setPosition3DHandler([](uint64_t, const Vector3f& position, float)
                               { return position.x <= 5.0f; });
    EXPECT_EQ(read(player3DPositionBytes({10.0f, 0.0f, 0.0f}), *m_sender),
              server::CommandResult::unauthorized);
    EXPECT_FLOAT_EQ(m_sender->getObject3D().getPosition().x, 0.0f);
    EXPECT_TRUE(targetMessages.empty());
    EXPECT_EQ(read(player3DPositionBytes({4.0f, 0.0f, 0.0f}), *m_sender),
              server::CommandResult::success);
    EXPECT_EQ(targetMessages.size(), 1);
}

TEST_F(GameplaySpecTest, Player3DPositionUpdatesServerAndBroadcasts)
{
    setUpRoom();
    auto targetMessages = receivedMessages(*m_target);

    const Vector3f position(10.0f, 20.0f, 30.0f);
    ASSERT_EQ(read(player3DPositionBytes(position), *m_sender), server::CommandResult::success);

    auto serverPosition = m_sender->getObject3D().getPosition();
    EXPECT_FLOAT_EQ(serverPosition.x, position.x);
    EXPECT_FLOAT_EQ(serverPosition.y, position.y);
    EXPECT_FLOAT_EQ(serverPosition.z, position.z);

    ASSERT_EQ(targetMessages.size(), 1);
    const auto& msg = targetMessages[0];
    EXPECT_EQ(msg.at("action").as_string(), "position");
    EXPECT_EQ(Util::toUint64(msg.at("room_id")), ROOM_ID);
    EXPECT_EQ(Util::toUint64(msg.at("client_id")), SENDER_ID);
    EXPECT_EQ(Util::toUint64(msg.at("callback")), MESSAGE_ID);
    EXPECT_DOUBLE_EQ(msg.at("x").as_double(), position.x);
    EXPECT_DOUBLE_EQ(msg.at("y").as_double(), position.y);
    EXPECT_DOUBLE_EQ(msg.at("z").as_double(), position.z);
}

TEST_F(GameplaySpecTest, Player3DPositionWithYawUpdatesServerAndBroadcasts)
{
    setUpRoom();
    auto targetMessages = receivedMessages(*m_target);

    auto bytes = player3DPositionBytes({10.0f, 20.0f, 30.0f});
    auto yawBytes = Util::convertToByteVector(1.25f);
    bytes.insert(bytes.end(), yawBytes.begin(), yawBytes.end());
    ASSERT_EQ(read(bytes, *m_sender), server::CommandResult::success);
    EXPECT_FLOAT_EQ(m_sender->getObject3D().getYaw(), 1.25f);
    ASSERT_EQ(targetMessages.size(), 1);
    EXPECT_DOUBLE_EQ(targetMessages[0].at("yaw").as_double(), 1.25);
}

TEST_F(GameplaySpecTest, JoiningPlayerReceivesExistingPlayerYaw)
{
    server::RoomStorage::add(server::Room(RoomData(SENDER_ID, "gameplay_room", ROOM_ID)));
    auto room = server::RoomStorage::getRoomById(ROOM_ID);
    room->addAdmittedUser(TARGET_ID);
    room->joinRoom(SENDER_ID);
    m_sender->setRoomId(ROOM_ID);
    m_sender->setBoostTCPSend([](const nx_data&) {});
    m_sender->getObject3D().setPosition({10.0f, 20.0f, 30.0f});
    m_sender->getObject3D().setYaw(1.25f);

    auto targetMessages = receivedMessages(*m_target);
    nx_data joinBytes{static_cast<uint8_t>(CommandType::room),
                      static_cast<uint8_t>(RoomCommandType::Root::management),
                      static_cast<uint8_t>(RoomCommandType::Management::join)};
    auto roomBytes = Util::convertToByteVector(ROOM_ID);
    joinBytes.insert(joinBytes.end(), roomBytes.begin(), roomBytes.end());

    ASSERT_EQ(read(joinBytes, *m_target), server::CommandResult::success);
    auto position = std::find_if(targetMessages.begin(), targetMessages.end(),
                                 [](const auto& message)
                                 {
                                     return message.at("type").as_string() == "player_3D" &&
                                            message.at("action").as_string() == "position";
                                 });
    ASSERT_NE(position, targetMessages.end());
    EXPECT_EQ(Util::toUint64(position->at("client_id")), SENDER_ID);
    EXPECT_DOUBLE_EQ(position->at("yaw").as_double(), 1.25);
}

TEST_F(GameplaySpecTest, Player3DDimensionUpdatesServerAndBroadcasts)
{
    setUpRoom();
    auto targetMessages = receivedMessages(*m_target);

    const Vector3f dimensions(2.0f, 4.0f, 6.0f);
    ASSERT_EQ(read(player3DDimensionBytes(dimensions), *m_sender), server::CommandResult::success);

    auto serverDimensions = m_sender->getObject3D().getDimensions();
    EXPECT_FLOAT_EQ(serverDimensions.x, dimensions.x);
    EXPECT_FLOAT_EQ(serverDimensions.y, dimensions.y);
    EXPECT_FLOAT_EQ(serverDimensions.z, dimensions.z);

    ASSERT_EQ(targetMessages.size(), 1);
    const auto& msg = targetMessages[0];
    EXPECT_EQ(msg.at("action").as_string(), "dimension");
    EXPECT_EQ(Util::toUint64(msg.at("callback")), MESSAGE_ID);
    EXPECT_DOUBLE_EQ(msg.at("x").as_double(), dimensions.x);
    EXPECT_DOUBLE_EQ(msg.at("y").as_double(), dimensions.y);
    EXPECT_DOUBLE_EQ(msg.at("z").as_double(), dimensions.z);
}

TEST_F(GameplaySpecTest, PlayerDimensionsRequireServerApproval)
{
    setUpRoom();
    auto room = server::RoomStorage::getRoomById(ROOM_ID);
    auto messages = receivedMessages(*m_target);
    room->setDimension2DHandler({});
    room->setDimension3DHandler({});
    EXPECT_EQ(read(player2DDimensionBytes({2.0f, 3.0f}), *m_sender),
              server::CommandResult::unauthorized);
    EXPECT_EQ(read(player3DDimensionBytes({2.0f, 3.0f, 4.0f}), *m_sender),
              server::CommandResult::unauthorized);

    room->setDimension2DHandler([](uint64_t, const Vector2f& dimensions)
                                { return dimensions.x <= 2.0f; });
    room->setDimension3DHandler([](uint64_t, const Vector3f& dimensions)
                                { return dimensions.x <= 2.0f; });
    EXPECT_EQ(read(player2DDimensionBytes({3.0f, 3.0f}), *m_sender),
              server::CommandResult::unauthorized);
    EXPECT_EQ(read(player3DDimensionBytes({3.0f, 3.0f, 4.0f}), *m_sender),
              server::CommandResult::unauthorized);
    EXPECT_FLOAT_EQ(m_sender->getObject2D().getDimensions().x, 1.0f);
    EXPECT_FLOAT_EQ(m_sender->getObject3D().getDimensions().x, 1.0f);
    EXPECT_TRUE(messages.empty());
    EXPECT_EQ(read(player2DDimensionBytes({2.0f, 3.0f}), *m_sender),
              server::CommandResult::success);
    EXPECT_EQ(read(player3DDimensionBytes({2.0f, 3.0f, 4.0f}), *m_sender),
              server::CommandResult::success);
    EXPECT_EQ(messages.size(), 2);
}

TEST_F(GameplaySpecTest, Player3DMovementAppliesDisplacementAndBroadcasts)
{
    setUpRoom();
    auto targetMessages = receivedMessages(*m_target);

    // The movement command displaces the player once: position + velocity * delta.
    const Vector3f velocity(10.0f, 0.0f, 0.0f);
    ASSERT_EQ(read(player3DMovementBytes(velocity, 0.1f), *m_sender), server::CommandResult::success);

    std::this_thread::sleep_for(std::chrono::milliseconds(100));

    auto serverPosition = m_sender->getObject3D().getPosition();
    EXPECT_NEAR(serverPosition.x, 10.0f * 0.1f, 0.01f);
    EXPECT_FLOAT_EQ(serverPosition.y, 0.0f);
    EXPECT_FLOAT_EQ(serverPosition.z, 0.0f);

    ASSERT_GE(targetMessages.size(), 1);
    const auto& msg = targetMessages[0];
    EXPECT_EQ(msg.at("action").as_string(), "movement");
    EXPECT_EQ(Util::toUint64(msg.at("callback")), MESSAGE_ID);
    EXPECT_NEAR(msg.at("x").as_double(), 10.0f * 0.1f, 0.01);
}

TEST_F(GameplaySpecTest, MovementRequiresAnInputHandlerOrLegacyOptIn)
{
    setUpRoom(false);
    auto room = server::RoomStorage::getRoomById(ROOM_ID);
    EXPECT_FALSE(room->isLegacyClientMovementAllowed());
    int deliveries = 0;
    m_target->setBoostTCPSend([&](const nx_data&)
                              { ++deliveries; });

    EXPECT_EQ(read(player3DMovementBytes({1.0f, 0.0f, 0.0f}, 0.1f), *m_sender),
              server::CommandResult::unauthorized);
    EXPECT_EQ(read(player2DMovementBytes({1.0f, 0.0f}, 0.1f), *m_sender),
              server::CommandResult::unauthorized);
    EXPECT_FLOAT_EQ(m_sender->getObject3D().getPosition().x, 0.0f);
    EXPECT_FLOAT_EQ(m_sender->getObject2D().getPosition().x, 0.0f);
    EXPECT_EQ(deliveries, 0);
}

TEST_F(GameplaySpecTest, InputHandlersReceiveBoundedDirectionWithoutApplyingClientDuration)
{
    setUpRoom(false);
    auto room = server::RoomStorage::getRoomById(ROOM_ID);
    EXPECT_FALSE(room->isLegacyClientMovementAllowed());
    int threeDCalls = 0;
    int twoDCalls = 0;
    room->setMovementInputHandler([&](uint64_t id, const Vector3f& input, float yaw)
                                  {
        EXPECT_EQ(id, SENDER_ID);
        EXPECT_FLOAT_EQ(input.x, 0.5f);
        EXPECT_FLOAT_EQ(input.y, threeDCalls == 0 ? 0.0f : 7.0f);
        EXPECT_FLOAT_EQ(yaw, 0.0f);
        ++threeDCalls;
        return true; });
    room->setMovement2DInputHandler([&](uint64_t id, const Vector2f& input)
                                    {
        EXPECT_EQ(id, SENDER_ID);
        EXPECT_FLOAT_EQ(input.x, 0.5f);
        ++twoDCalls;
        return true; });

    EXPECT_EQ(read(player3DMovementBytes({0.5f, 0.0f, 0.0f}, 1000.0f), *m_sender),
              server::CommandResult::success);
    EXPECT_EQ(read(player3DMovementBytes({0.5f, 7.0f, 0.0f}, 0.0f), *m_sender),
              server::CommandResult::success);
    EXPECT_EQ(read(player3DMovementBytes({0.5f, 1.5f, 0.0f}, 0.0f), *m_sender),
              server::CommandResult::invalid_input);
    EXPECT_EQ(read(player3DMovementBytes({0.5f, 8.0f, 0.0f}, 0.0f), *m_sender),
              server::CommandResult::invalid_input);
    EXPECT_EQ(read(player2DMovementBytes({0.5f, 0.0f}, 1000.0f), *m_sender),
              server::CommandResult::success);
    EXPECT_EQ(read(player3DMovementBytes({2.0f, 0.0f, 0.0f}, 0.1f), *m_sender),
              server::CommandResult::invalid_input);
    EXPECT_EQ(read(player2DMovementBytes({2.0f, 0.0f}, 0.1f), *m_sender),
              server::CommandResult::invalid_input);
    EXPECT_EQ(threeDCalls, 2);
    EXPECT_EQ(twoDCalls, 1);
    EXPECT_FLOAT_EQ(m_sender->getObject3D().getPosition().x, 0.0f);
    EXPECT_FLOAT_EQ(m_sender->getObject2D().getPosition().x, 0.0f);
}

TEST_F(GameplaySpecTest, Player3DMovementRejectsExcessiveDelta)
{
    setUpRoom();
    auto targetMessages = receivedMessages(*m_target);

    EXPECT_EQ(read(player3DMovementBytes({100.0f, 0.0f, 0.0f}, 1000.0f), *m_sender),
              server::CommandResult::invalid_input);
    EXPECT_FLOAT_EQ(m_sender->getObject3D().getPosition().x, 0.0f);
    EXPECT_TRUE(targetMessages.empty());
}

TEST_F(GameplaySpecTest, Player3DMovementCannotSpendMoreThanElapsedTime)
{
    setUpRoom();
    auto targetMessages = receivedMessages(*m_target);
    const auto move = player3DMovementBytes({100.0f, 0.0f, 0.0f}, 0.25f);

    ASSERT_EQ(read(move, *m_sender), server::CommandResult::success);
    EXPECT_EQ(read(move, *m_sender), server::CommandResult::invalid_input);
    EXPECT_FLOAT_EQ(m_sender->getObject3D().getPosition().x, 25.0f);
    EXPECT_EQ(targetMessages.size(), 1);
}

TEST_F(GameplaySpecTest, Player3DMovementWithYawUpdatesServerAndBroadcasts)
{
    setUpRoom();
    auto targetMessages = receivedMessages(*m_target);

    auto bytes = player3DMovementBytes({10.0f, 0.0f, 0.0f}, 0.1f);
    auto yawBytes = Util::convertToByteVector(-0.75f);
    bytes.insert(bytes.end(), yawBytes.begin(), yawBytes.end());
    ASSERT_EQ(read(bytes, *m_sender), server::CommandResult::success);
    EXPECT_FLOAT_EQ(m_sender->getObject3D().getYaw(), -0.75f);
    ASSERT_EQ(targetMessages.size(), 1);
    EXPECT_DOUBLE_EQ(targetMessages[0].at("yaw").as_double(), -0.75);
}

TEST_F(GameplaySpecTest, Player2DPositionNotInRoomFails)
{
    EXPECT_EQ(read(player2DPositionBytes({1.0f, 2.0f}), *m_sender), server::CommandResult::error);
}

TEST_F(GameplaySpecTest, Player2DPositionRequiresServerApproval)
{
    setUpRoom();
    auto room = server::RoomStorage::getRoomById(ROOM_ID);
    auto targetMessages = receivedMessages(*m_target);
    room->setPosition2DHandler({});

    EXPECT_EQ(read(player2DPositionBytes({10.0f, 0.0f}), *m_sender),
              server::CommandResult::unauthorized);
    room->setPosition2DHandler([](uint64_t, const Vector2f& position)
                               { return position.x <= 5.0f; });
    EXPECT_EQ(read(player2DPositionBytes({10.0f, 0.0f}), *m_sender),
              server::CommandResult::unauthorized);
    EXPECT_FLOAT_EQ(m_sender->getObject2D().getPosition().x, 0.0f);
    EXPECT_TRUE(targetMessages.empty());
    EXPECT_EQ(read(player2DPositionBytes({4.0f, 0.0f}), *m_sender),
              server::CommandResult::success);
    EXPECT_EQ(targetMessages.size(), 1);
}

TEST_F(GameplaySpecTest, Player2DPositionRejectsTeleportAfterInitialPlacement)
{
    setUpRoom();
    command.getServerConfig().getGameplayLimits().setMaxMovementSpeed(100.0f);
    auto targetMessages = receivedMessages(*m_target);
    auto room = server::RoomStorage::getRoomById(ROOM_ID);
    int handlerCalls = 0;
    room->setPosition2DHandler([&](uint64_t, const Vector2f&)
                               {
                                   ++handlerCalls;
                                   return true; });

    ASSERT_EQ(read(player2DPositionBytes({0.0f, 0.0f}), *m_sender),
              server::CommandResult::success);
    EXPECT_EQ(read(player2DPositionBytes({200.0f, 0.0f}), *m_sender),
              server::CommandResult::invalid_input);

    const auto serverPosition = m_sender->getObject2D().getPosition();
    EXPECT_FLOAT_EQ(serverPosition.x, 0.0f);
    EXPECT_FLOAT_EQ(serverPosition.y, 0.0f);
    EXPECT_EQ(handlerCalls, 2);
    EXPECT_EQ(targetMessages.size(), 1);
}

TEST_F(GameplaySpecTest, Player2DPositionRejectsOutOfBoundsAndAcceptsBoundary)
{
    setUpRoom();
    command.getServerConfig().getGameplayLimits().setMaxHorizontalPosition(50.0f);
    auto room = server::RoomStorage::getRoomById(ROOM_ID);
    auto targetMessages = receivedMessages(*m_target);
    int handlerCalls = 0;
    room->setPosition2DHandler([&](uint64_t, const Vector2f& position)
                               {
                                   ++handlerCalls;
                                   EXPECT_FLOAT_EQ(position.x, 50.0f);
                                   EXPECT_FLOAT_EQ(position.y, -50.0f);
                                   return true; });

    EXPECT_EQ(read(player2DPositionBytes({51.0f, 0.0f}), *m_sender),
              server::CommandResult::invalid_input);
    EXPECT_EQ(read(player2DPositionBytes({0.0f, -51.0f}), *m_sender),
              server::CommandResult::invalid_input);
    EXPECT_EQ(handlerCalls, 0);
    EXPECT_FLOAT_EQ(m_sender->getObject2D().getPosition().x, 0.0f);
    EXPECT_FLOAT_EQ(m_sender->getObject2D().getPosition().y, 0.0f);
    EXPECT_TRUE(targetMessages.empty());

    EXPECT_EQ(read(player2DPositionBytes({50.0f, -50.0f}), *m_sender),
              server::CommandResult::success);
    EXPECT_EQ(handlerCalls, 1);
    ASSERT_EQ(targetMessages.size(), 1);
    EXPECT_DOUBLE_EQ(targetMessages[0].at("x").as_double(), 50.0);
    EXPECT_DOUBLE_EQ(targetMessages[0].at("y").as_double(), -50.0);
}

TEST_F(GameplaySpecTest, Player2DPositionRequiresRoomOptIn)
{
    setUpRoom();
    auto room = server::RoomStorage::getRoomById(ROOM_ID);
    room->setClientPositionAllowed(false);
    auto targetMessages = receivedMessages(*m_target);

    EXPECT_EQ(read(player2DPositionBytes({1.0f, 2.0f}), *m_sender),
              server::CommandResult::invalid_input);
    EXPECT_FLOAT_EQ(m_sender->getObject2D().getPosition().x, 0.0f);
    EXPECT_TRUE(targetMessages.empty());
}

TEST_F(GameplaySpecTest, Player2DPositionRejectsMalformedAndNonFiniteValues)
{
    setUpRoom();
    auto targetMessages = receivedMessages(*m_target);
    const auto valid = player2DPositionBytes({1.0f, 2.0f});
    auto truncated = valid;
    truncated.pop_back();
    auto extended = valid;
    extended.push_back(0);

    EXPECT_EQ(read(truncated, *m_sender), server::CommandResult::invalid_input);
    EXPECT_EQ(read(extended, *m_sender), server::CommandResult::invalid_input);
    EXPECT_EQ(read(player2DPositionBytes({std::numeric_limits<float>::quiet_NaN(), 2.0f}),
                   *m_sender),
              server::CommandResult::invalid_input);
    EXPECT_EQ(read(player2DPositionBytes({1.0f, std::numeric_limits<float>::infinity()}),
                   *m_sender),
              server::CommandResult::invalid_input);
    EXPECT_FLOAT_EQ(m_sender->getObject2D().getPosition().x, 0.0f);
    EXPECT_TRUE(targetMessages.empty());
}

TEST_F(GameplaySpecTest, Player2DPositionUpdatesServerAndBroadcasts)
{
    setUpRoom();
    auto targetMessages = receivedMessages(*m_target);

    const Vector2f position(15.0f, 25.0f);
    ASSERT_EQ(read(player2DPositionBytes(position), *m_sender), server::CommandResult::success);

    auto serverPosition = m_sender->getObject2D().getPosition();
    EXPECT_FLOAT_EQ(serverPosition.x, position.x);
    EXPECT_FLOAT_EQ(serverPosition.y, position.y);

    ASSERT_EQ(targetMessages.size(), 1);
    const auto& msg = targetMessages[0];
    EXPECT_EQ(msg.at("action").as_string(), "position");
    EXPECT_EQ(Util::toUint64(msg.at("callback")), MESSAGE_ID);
    EXPECT_DOUBLE_EQ(msg.at("x").as_double(), position.x);
    EXPECT_DOUBLE_EQ(msg.at("y").as_double(), position.y);
}

TEST_F(GameplaySpecTest, PlayerDimensionsRejectUnsafeValuesWithoutMutationOrBroadcast)
{
    setUpRoom();
    auto messages = receivedMessages(*m_target);
    command.getServerConfig().getGameplayLimits().setMaxHorizontalPosition(10.0f);
    for (const float invalid : {0.0f, -1.0f, 11.0f,
                                std::numeric_limits<float>::quiet_NaN(),
                                std::numeric_limits<float>::infinity()})
    {
        EXPECT_EQ(read(player2DDimensionBytes({invalid, 1}), *m_sender), server::CommandResult::invalid_input);
        EXPECT_EQ(read(player3DDimensionBytes({1, 1, invalid}), *m_sender), server::CommandResult::invalid_input);
    }
    auto truncated = player2DDimensionBytes({1, 1});
    truncated.pop_back();
    EXPECT_EQ(read(truncated, *m_sender), server::CommandResult::invalid_input);
    auto extended = player3DDimensionBytes({1, 1, 1});
    extended.push_back(0);
    EXPECT_EQ(read(extended, *m_sender), server::CommandResult::invalid_input);
    EXPECT_TRUE(messages.empty());
    EXPECT_FLOAT_EQ(m_sender->getObject2D().getDimensions().x, 1.0f);
    EXPECT_FLOAT_EQ(m_sender->getObject3D().getDimensions().z, 1.0f);
    EXPECT_EQ(read(player2DDimensionBytes({10, 10}), *m_sender), server::CommandResult::success);
    EXPECT_EQ(read(player3DDimensionBytes({10, 10, 10}), *m_sender), server::CommandResult::success);
}

TEST_F(GameplaySpecTest, Player2DShootRejectsMalformedAndNonFiniteDirections)
{
    setUpRoom();
    auto messages = receivedMessages(*m_target);
    auto request = [](Vector2f direction)
    {
        nx_data bytes{static_cast<uint8_t>(CommandType::room),
                      static_cast<uint8_t>(RoomCommandType::Root::player_2D),
                      static_cast<uint8_t>(RoomCommandType::PlayerType::shoot)};
        auto payload = Util::convertToByteVector(direction);
        bytes.insert(bytes.end(), payload.begin(), payload.end());
        return bytes;
    };
    for (const auto direction : {Vector2f{std::numeric_limits<float>::quiet_NaN(), 1},
                                 Vector2f{1, std::numeric_limits<float>::infinity()}})
        EXPECT_EQ(read(request(direction), *m_sender), server::CommandResult::invalid_input);
    auto malformed = request({1, 0});
    malformed.pop_back();
    EXPECT_EQ(read(malformed, *m_sender), server::CommandResult::invalid_input);
    malformed = request({1, 0});
    malformed.push_back(0);
    EXPECT_EQ(read(malformed, *m_sender), server::CommandResult::invalid_input);
    EXPECT_EQ(read(request({0, 0}), *m_sender), server::CommandResult::failure);
    EXPECT_TRUE(messages.empty());
    for (const float magnitude : {std::numeric_limits<float>::max(), std::numeric_limits<float>::min()})
    {
        ASSERT_EQ(read(request({magnitude, magnitude}), *m_sender), server::CommandResult::success);
        const auto& message = messages.back();
        EXPECT_NEAR(message.at("x").as_double(), std::sqrt(0.5), 0.00001);
        EXPECT_NEAR(message.at("y").as_double(), std::sqrt(0.5), 0.00001);
    }
}

TEST_F(GameplaySpecTest, Player2DShootRequiresServerApproval)
{
    setUpRoom();
    auto room = server::RoomStorage::getRoomById(ROOM_ID);
    auto messages = receivedMessages(*m_target);
    nx_data bytes{static_cast<uint8_t>(CommandType::room),
                  static_cast<uint8_t>(RoomCommandType::Root::player_2D),
                  static_cast<uint8_t>(RoomCommandType::PlayerType::shoot)};
    auto payload = Util::convertToByteVector(Vector2f{3.0f, 4.0f});
    bytes.insert(bytes.end(), payload.begin(), payload.end());
    room->setShot2DHandler({});
    EXPECT_EQ(read(bytes, *m_sender), server::CommandResult::unauthorized);
    room->setShot2DHandler([](uint64_t, const Vector2f&)
                           { return false; });
    EXPECT_EQ(read(bytes, *m_sender), server::CommandResult::unauthorized);
    EXPECT_TRUE(messages.empty());
    room->setShot2DHandler([](uint64_t, const Vector2f& direction)
                           { return direction.x > 0.59f && direction.x < 0.61f &&
                                    direction.y > 0.79f && direction.y < 0.81f; });
    EXPECT_EQ(read(bytes, *m_sender), server::CommandResult::success);
    EXPECT_EQ(messages.size(), 1);
}

TEST_F(GameplaySpecTest, Player2DShootEnforcesServerRateLimit)
{
    setUpRoom();
    command.getServerConfig().getGameplayLimits().setMaxShootingRate(1.0f);
    auto messages = receivedMessages(*m_target);
    nx_data bytes{static_cast<uint8_t>(CommandType::room),
                  static_cast<uint8_t>(RoomCommandType::Root::player_2D),
                  static_cast<uint8_t>(RoomCommandType::PlayerType::shoot)};
    auto payload = Util::convertToByteVector(Vector2f{1.0f, 0.0f});
    bytes.insert(bytes.end(), payload.begin(), payload.end());
    EXPECT_EQ(read(bytes, *m_sender), server::CommandResult::success);
    EXPECT_EQ(read(bytes, *m_sender), server::CommandResult::invalid_input);
    EXPECT_EQ(messages.size(), 1);
}

TEST_F(GameplaySpecTest, Player2DDimensionUpdatesServerAndBroadcasts)
{
    setUpRoom();
    auto targetMessages = receivedMessages(*m_target);

    const Vector2f dimensions(3.0f, 5.0f);
    ASSERT_EQ(read(player2DDimensionBytes(dimensions), *m_sender), server::CommandResult::success);

    auto serverDimensions = m_sender->getObject2D().getDimensions();
    EXPECT_FLOAT_EQ(serverDimensions.x, dimensions.x);
    EXPECT_FLOAT_EQ(serverDimensions.y, dimensions.y);

    ASSERT_EQ(targetMessages.size(), 1);
    const auto& msg = targetMessages[0];
    EXPECT_EQ(msg.at("action").as_string(), "dimension");
    EXPECT_EQ(Util::toUint64(msg.at("callback")), MESSAGE_ID);
    EXPECT_DOUBLE_EQ(msg.at("x").as_double(), dimensions.x);
    EXPECT_DOUBLE_EQ(msg.at("y").as_double(), dimensions.y);
}

TEST_F(GameplaySpecTest, Player2DMovementAppliesDisplacement)
{
    setUpRoom();
    auto targetMessages = receivedMessages(*m_target);

    // The displacement is applied during dispatch.
    const Vector2f velocity(2.0f, 0.0f);
    ASSERT_EQ(read(player2DMovementBytes(velocity, 0.05f), *m_sender), server::CommandResult::success);

    // The final server position matches the target displacement.
    auto serverPosition = m_sender->getObject2D().getPosition();
    EXPECT_NEAR(serverPosition.x, 2.0f * 1.0f, 0.01f);
    EXPECT_FLOAT_EQ(serverPosition.y, 0.0f);

    // The broadcast carries the updated position.
    bool foundUpdate = false;
    for (const auto& msg : targetMessages)
    {
        if (msg.at("action").as_string() == "movement")
        {
            foundUpdate = true;
            EXPECT_GT(msg.at("x").as_double(), 0.0);
            break;
        }
    }
    EXPECT_TRUE(foundUpdate);
}

TEST_F(GameplaySpecTest, Player2DMovementRejectsExcessiveDelta)
{
    setUpRoom();
    auto targetMessages = receivedMessages(*m_target);

    EXPECT_EQ(read(player2DMovementBytes({2.0f, 0.0f}, 1000.0f), *m_sender),
              server::CommandResult::invalid_input);
    EXPECT_FLOAT_EQ(m_sender->getObject2D().getPosition().x, 0.0f);
    EXPECT_TRUE(targetMessages.empty());
}

TEST_F(GameplaySpecTest, Player2DMovementRejectsExcessiveSpeed)
{
    setUpRoom();
    auto targetMessages = receivedMessages(*m_target);

    EXPECT_EQ(read(player2DMovementBytes({20.0f, 0.0f}, 0.1f), *m_sender),
              server::CommandResult::invalid_input);
    EXPECT_FLOAT_EQ(m_sender->getObject2D().getPosition().x, 0.0f);
    EXPECT_TRUE(targetMessages.empty());
}

TEST_F(GameplaySpecTest, Player2DMovementSharesElapsedTimeBudget)
{
    setUpRoom();
    auto targetMessages = receivedMessages(*m_target);

    ASSERT_EQ(read(player2DMovementBytes({2.0f, 0.0f}, 0.25f), *m_sender),
              server::CommandResult::success);
    EXPECT_EQ(read(player3DMovementBytes({100.0f, 0.0f, 0.0f}, 0.25f), *m_sender),
              server::CommandResult::invalid_input);
    EXPECT_FLOAT_EQ(m_sender->getObject2D().getPosition().x, 2.0f);
    EXPECT_FLOAT_EQ(m_sender->getObject3D().getPosition().x, 0.0f);
    EXPECT_EQ(targetMessages.size(), 1);
}

TEST(UserMovementBudgetTest, RefillsOnlyWithElapsedTime)
{
    server::User user(123, "127.0.0.1");
    const auto start = std::chrono::steady_clock::time_point{};

    EXPECT_TRUE(user.acceptMovementDuration(start, 0.2f));
    EXPECT_FALSE(user.acceptMovementDuration(start, 0.1f));
    EXPECT_TRUE(user.acceptMovementDuration(start + std::chrono::milliseconds(100), 0.1f));
    EXPECT_FALSE(user.acceptMovementDuration(start + std::chrono::milliseconds(100), 0.1f));
    EXPECT_TRUE(user.acceptMovementDuration(start + std::chrono::milliseconds(400), 0.25f));
    EXPECT_FALSE(user.acceptMovementDuration(start + std::chrono::milliseconds(400), 0.01f));
}

TEST(UserMovementBudgetTest, ConcurrentRequestsShareOneBudget)
{
    server::User user(123, "127.0.0.1");
    const auto now = std::chrono::steady_clock::now();
    std::atomic<int> accepted{0};
    std::vector<std::thread> workers;
    for (int i = 0; i < 8; ++i)
    {
        workers.emplace_back([&]
                             {
                                 if (user.acceptMovementDuration(now, 0.25f))
                                     ++accepted; });
    }
    for (auto& worker : workers)
        worker.join();
    EXPECT_EQ(accepted.load(), 1);
}

TEST_F(GameplaySpecTest, CreateObject2DAddsStaticObjectAndBroadcasts)
{
    setUpRoom();
    allowClientObjects();
    auto targetMessages = receivedMessages(*m_target);

    const Vector2f position(7.0f, 8.0f);
    const Vector2f dimensions(2.0f, 3.0f);
    ASSERT_EQ(read(createObject2DBytes(position, dimensions, "sprites/tree.png"), *m_sender),
              server::CommandResult::success);

    auto room = server::RoomStorage::getRoomById(ROOM_ID);
    ASSERT_EQ(room->getObjects2D().size(), 1);
    const auto& object = room->getObjects2D()[0];
    EXPECT_FLOAT_EQ(object.getPosition().x, position.x);
    EXPECT_FLOAT_EQ(object.getPosition().y, position.y);
    EXPECT_FLOAT_EQ(object.getDimensions().x, dimensions.x);
    EXPECT_FLOAT_EQ(object.getDimensions().y, dimensions.y);
    EXPECT_EQ(object.getFilepath(), "sprites/tree.png");

    ASSERT_EQ(targetMessages.size(), 1);
    const auto& msg = targetMessages[0];
    EXPECT_EQ(msg.at("type").as_string(), "object_2D");
    EXPECT_EQ(msg.at("action").as_string(), "create");
    EXPECT_EQ(Util::toUint64(msg.at("id")), object.getId());
    EXPECT_EQ(Util::toUint64(msg.at("callback")), MESSAGE_ID);
    EXPECT_DOUBLE_EQ(msg.at("x").as_double(), position.x);
    EXPECT_DOUBLE_EQ(msg.at("y").as_double(), position.y);
    EXPECT_DOUBLE_EQ(msg.at("width").as_double(), dimensions.x);
    EXPECT_DOUBLE_EQ(msg.at("height").as_double(), dimensions.y);
    EXPECT_EQ(msg.at("filepath").as_string(), "sprites/tree.png");
}

TEST_F(GameplaySpecTest, DestroyObject2DRemovesObjectAndBroadcasts)
{
    setUpRoom();
    allowClientObjects();
    auto room = server::RoomStorage::getRoomById(ROOM_ID);
    room->addObject(Object2D(OBJECT_ID, Vector2f(1.0f, 2.0f), Vector2f(3.0f, 4.0f)));

    auto targetMessages = receivedMessages(*m_target);
    ASSERT_EQ(read(destroyObject2DBytes(OBJECT_ID), *m_sender), server::CommandResult::success);

    EXPECT_TRUE(room->getObjects2D().empty());

    ASSERT_EQ(targetMessages.size(), 1);
    const auto& msg = targetMessages[0];
    EXPECT_EQ(msg.at("type").as_string(), "object_2D");
    EXPECT_EQ(msg.at("action").as_string(), "destroy");
    EXPECT_EQ(Util::toUint64(msg.at("id")), OBJECT_ID);
}

TEST_F(GameplaySpecTest, MoveObject2DOffsetsPositionAndBroadcasts)
{
    setUpRoom();
    allowClientObjects();
    auto room = server::RoomStorage::getRoomById(ROOM_ID);
    room->addObject(Object2D(OBJECT_ID, Vector2f(1.0f, 2.0f), Vector2f(3.0f, 4.0f)));

    auto targetMessages = receivedMessages(*m_target);
    const Vector2f offset(5.0f, -2.0f);
    ASSERT_EQ(read(moveObject2DBytes(OBJECT_ID, offset), *m_sender), server::CommandResult::success);

    const auto& object = room->getObjects2D()[0];
    EXPECT_FLOAT_EQ(object.getPosition().x, 1.0f + offset.x);
    EXPECT_FLOAT_EQ(object.getPosition().y, 2.0f + offset.y);

    ASSERT_EQ(targetMessages.size(), 1);
    const auto& msg = targetMessages[0];
    EXPECT_EQ(msg.at("action").as_string(), "move");
    EXPECT_EQ(Util::toUint64(msg.at("id")), OBJECT_ID);
    EXPECT_DOUBLE_EQ(msg.at("x").as_double(), 1.0f + offset.x);
    EXPECT_DOUBLE_EQ(msg.at("y").as_double(), 2.0f + offset.y);
}

TEST_F(GameplaySpecTest, MoveObject2DUnknownObjectFails)
{
    setUpRoom();
    allowClientObjects();

    EXPECT_EQ(read(moveObject2DBytes(OBJECT_ID, Vector2f(1.0f, 1.0f)), *m_sender),
              server::CommandResult::failure);
}

TEST_F(GameplaySpecTest, CreateObject3DAddsStaticObjectAndBroadcasts)
{
    setUpRoom();
    allowClientObjects();
    auto targetMessages = receivedMessages(*m_target);

    const Vector3f position(1.0f, 2.0f, 3.0f);
    const Vector3f dimensions(4.0f, 5.0f, 6.0f);
    ASSERT_EQ(read(createObject3DBytes(position, dimensions, "models/house.obj"), *m_sender),
              server::CommandResult::success);

    auto room = server::RoomStorage::getRoomById(ROOM_ID);
    ASSERT_EQ(room->getObjects3D().size(), 1);
    const auto& object = room->getObjects3D()[0];
    EXPECT_FLOAT_EQ(object.getPosition().x, position.x);
    EXPECT_FLOAT_EQ(object.getPosition().y, position.y);
    EXPECT_FLOAT_EQ(object.getPosition().z, position.z);
    EXPECT_FLOAT_EQ(object.getDimensions().x, dimensions.x);
    EXPECT_FLOAT_EQ(object.getDimensions().y, dimensions.y);
    EXPECT_FLOAT_EQ(object.getDimensions().z, dimensions.z);
    EXPECT_EQ(object.getFilepath(), "models/house.obj");

    ASSERT_EQ(targetMessages.size(), 1);
    const auto& msg = targetMessages[0];
    EXPECT_EQ(msg.at("type").as_string(), "object_3D");
    EXPECT_EQ(msg.at("action").as_string(), "create");
    EXPECT_EQ(Util::toUint64(msg.at("id")), object.getId());
    EXPECT_EQ(Util::toUint64(msg.at("callback")), MESSAGE_ID);
    EXPECT_DOUBLE_EQ(msg.at("x").as_double(), position.x);
    EXPECT_DOUBLE_EQ(msg.at("y").as_double(), position.y);
    EXPECT_DOUBLE_EQ(msg.at("z").as_double(), position.z);
    EXPECT_DOUBLE_EQ(msg.at("w").as_double(), dimensions.x);
    EXPECT_DOUBLE_EQ(msg.at("h").as_double(), dimensions.y);
    EXPECT_DOUBLE_EQ(msg.at("d").as_double(), dimensions.z);
    EXPECT_EQ(msg.at("filepath").as_string(), "models/house.obj");
}

TEST_F(GameplaySpecTest, DestroyObject3DRemovesObjectAndBroadcasts)
{
    setUpRoom();
    allowClientObjects();
    auto room = server::RoomStorage::getRoomById(ROOM_ID);
    room->addObject(Object3D(OBJECT_ID, Vector3f(1.0f, 2.0f, 3.0f), Vector3f(4.0f, 5.0f, 6.0f)));

    auto targetMessages = receivedMessages(*m_target);
    ASSERT_EQ(read(destroyObject3DBytes(OBJECT_ID), *m_sender), server::CommandResult::success);

    EXPECT_TRUE(room->getObjects3D().empty());

    ASSERT_EQ(targetMessages.size(), 1);
    const auto& msg = targetMessages[0];
    EXPECT_EQ(msg.at("type").as_string(), "object_3D");
    EXPECT_EQ(msg.at("action").as_string(), "destroy");
    EXPECT_EQ(Util::toUint64(msg.at("id")), OBJECT_ID);
}

TEST_F(GameplaySpecTest, MoveObject3DOffsetsPositionAndBroadcasts)
{
    setUpRoom();
    allowClientObjects();
    auto room = server::RoomStorage::getRoomById(ROOM_ID);
    room->addObject(Object3D(OBJECT_ID, Vector3f(1.0f, 2.0f, 3.0f), Vector3f(4.0f, 5.0f, 6.0f)));

    auto targetMessages = receivedMessages(*m_target);
    const Vector3f offset(5.0f, -2.0f, 1.0f);
    ASSERT_EQ(read(moveObject3DBytes(OBJECT_ID, offset), *m_sender), server::CommandResult::success);

    const auto& object = room->getObjects3D()[0];
    EXPECT_FLOAT_EQ(object.getPosition().x, 1.0f + offset.x);
    EXPECT_FLOAT_EQ(object.getPosition().y, 2.0f + offset.y);
    EXPECT_FLOAT_EQ(object.getPosition().z, 3.0f + offset.z);

    ASSERT_EQ(targetMessages.size(), 1);
    const auto& msg = targetMessages[0];
    EXPECT_EQ(msg.at("action").as_string(), "move");
    EXPECT_EQ(Util::toUint64(msg.at("id")), OBJECT_ID);
    EXPECT_DOUBLE_EQ(msg.at("x").as_double(), 1.0f + offset.x);
    EXPECT_DOUBLE_EQ(msg.at("y").as_double(), 2.0f + offset.y);
    EXPECT_DOUBLE_EQ(msg.at("z").as_double(), 3.0f + offset.z);
}

TEST_F(GameplaySpecTest, MoveObject3DUnknownObjectFails)
{
    setUpRoom();
    allowClientObjects();

    EXPECT_EQ(read(moveObject3DBytes(OBJECT_ID, Vector3f(1.0f, 1.0f, 1.0f)), *m_sender),
              server::CommandResult::failure);
}

TEST_F(GameplaySpecTest, ClientCreationRequiresHandlersEvenAfterOptIn)
{
    setUpRoom();
    auto room = server::RoomStorage::getRoomById(ROOM_ID);
    room->setClientObjectCreationAllowed(true);
    room->setClientGameItemCreationAllowed(true);
    auto messages = receivedMessages(*m_target);

    EXPECT_EQ(read(createObject2DBytes({1, 2}, {1, 1}, "sprites/tree.png"), *m_sender),
              server::CommandResult::unauthorized);
    EXPECT_EQ(read(createObject3DBytes({1, 2, 3}, {1, 1, 1}, "models/house.obj"), *m_sender),
              server::CommandResult::unauthorized);
    EXPECT_EQ(read(createMoving2DBytes({1, 2}, {1, 1}, {1, 0}, 0.1f,
                                       MovementType::linear, ""),
                   *m_sender),
              server::CommandResult::unauthorized);
    EXPECT_EQ(read(createMoving3DBytes({1, 2, 3}, {1, 1, 1}, {1, 0, 0}, 0.1f,
                                       MovementType::linear, ""),
                   *m_sender),
              server::CommandResult::unauthorized);
    EXPECT_EQ(read(createGameItemBytes({1, 2, 3}, {1, 1, 1}), *m_sender),
              server::CommandResult::unauthorized);
    EXPECT_TRUE(room->getObjects2D().empty());
    EXPECT_TRUE(room->getObjects3D().empty());
    EXPECT_TRUE(room->getGameItems().empty());
    EXPECT_TRUE(messages.empty());
}

TEST_F(GameplaySpecTest, ClientCreationHandlersReceiveProposedContent)
{
    setUpRoom();
    auto room = server::RoomStorage::getRoomById(ROOM_ID);
    room->setClientObjectCreationAllowed(true);
    room->setClientGameItemCreationAllowed(true);
    room->setObject2DCreationHandler(
            [](uint64_t playerId, const Vector2f& position, const Vector2f& dimensions,
               const std::string& filepath)
            { return playerId == SENDER_ID && position.x == 1 && dimensions.y == 1 &&
                     filepath == "sprites/tree.png"; });
    room->setObject3DCreationHandler(
            [](uint64_t playerId, const Vector3f& position, const Vector3f& dimensions,
               const std::string& filepath)
            { return playerId == SENDER_ID && position.z == 3 && dimensions.y == 1 &&
                     filepath == "models/house.obj"; });
    room->setGameItemCreationHandler(
            [](uint64_t playerId, const Vector3f& position, const Vector3f& dimensions,
               const std::string& type, const std::string& status, const std::string& filepath)
            { return playerId == SENDER_ID && position.z == 3 && dimensions.x == 1 &&
                     type == "health" && status == "ready" && filepath == "items/health.png"; });
    auto messages = receivedMessages(*m_target);
    EXPECT_EQ(read(createObject2DBytes({1, 2}, {1, 1}, "sprites/other.png"), *m_sender),
              server::CommandResult::unauthorized);
    EXPECT_EQ(read(createMoving3DBytes({1, 2, 3}, {1, 1, 1}, {1, 0, 0}, 0.1f,
                                       MovementType::linear, "models/other.obj"),
                   *m_sender),
              server::CommandResult::unauthorized);
    EXPECT_EQ(read(createGameItemBytes({1, 2, 3}, {1, 1, 1}, "weapon"), *m_sender),
              server::CommandResult::unauthorized);
    EXPECT_TRUE(messages.empty());
    EXPECT_EQ(read(createObject2DBytes({1, 2}, {1, 1}, "sprites/tree.png"), *m_target),
              server::CommandResult::unauthorized);
    EXPECT_EQ(read(createObject3DBytes({1, 2, 3}, {1, 1, 1}, "models/house.obj"), *m_target),
              server::CommandResult::unauthorized);
    EXPECT_EQ(read(createGameItemBytes({1, 2, 3}, {1, 1, 1}), *m_target),
              server::CommandResult::unauthorized);
    EXPECT_TRUE(room->getObjects2D().empty());
    EXPECT_TRUE(room->getObjects3D().empty());
    EXPECT_TRUE(room->getGameItems().empty());
}

TEST_F(GameplaySpecTest, ObjectCreationCapsCoverDimensionsAndMovingObjects)
{
    setUpRoom();
    allowClientObjects();
    command.getServerConfig().getRoomLimits().setMaxObjectsPerRoom(1);
    auto room = server::RoomStorage::getRoomById(ROOM_ID);
    auto messages = receivedMessages(*m_target);
    ASSERT_EQ(read(createObject3DBytes({1, 2, 3}, {1, 1, 1}, ""), *m_sender), server::CommandResult::success);
    EXPECT_EQ(read(createObject2DBytes({1, 2}, {1, 1}, ""), *m_sender), server::CommandResult::failure);
    EXPECT_EQ(read(createMoving2DBytes({1, 2}, {1, 1}, {1, 0}, 0.1f, MovementType::linear, ""), *m_sender), server::CommandResult::failure);
    EXPECT_EQ(read(createMoving3DBytes({1, 2, 3}, {1, 1, 1}, {1, 0, 0}, 0.1f, MovementType::linear, ""), *m_sender), server::CommandResult::failure);
    EXPECT_EQ(messages.size(), 1);
    ASSERT_EQ(room->getObjects3D().size(), 1);
    ASSERT_EQ(read(destroyObject3DBytes(room->getObjects3D()[0].getId()), *m_sender), server::CommandResult::success);
    EXPECT_EQ(read(createObject2DBytes({1, 2}, {1, 1}, ""), *m_sender), server::CommandResult::success);
    EXPECT_EQ(room->getObjects2D().size(), 1);
}

TEST_F(GameplaySpecTest, ItemCreationCapRecoversAfterDeletion)
{
    setUpRoom();
    auto room = server::RoomStorage::getRoomById(ROOM_ID);
    allowClientGameItems();
    command.getServerConfig().getRoomLimits().setMaxGameItemsPerRoom(1);
    const auto bytes = createGameItemBytes({1, 2, 3}, {1, 1, 1});
    ASSERT_EQ(read(bytes, *m_sender), server::CommandResult::success);
    auto messages = receivedMessages(*m_target);
    EXPECT_EQ(read(bytes, *m_sender), server::CommandResult::failure);
    EXPECT_TRUE(messages.empty());
    ASSERT_EQ(room->getGameItems().size(), 1);
    ASSERT_EQ(read(gameItemActionBytes(RoomCommandType::GameItemAction::destroy, room->getGameItems()[0].getId()), *m_sender), server::CommandResult::success);
    EXPECT_EQ(read(bytes, *m_sender), server::CommandResult::success);
}

TEST_F(GameplaySpecTest, ObjectMutationsRequireRoomOptIn)
{
    setUpRoom();
    auto room = server::RoomStorage::getRoomById(ROOM_ID);
    ASSERT_FALSE(room->isClientObjectCreationAllowed());
    auto targetMessages = receivedMessages(*m_target);

    EXPECT_EQ(read(createObject2DBytes({1.0f, 2.0f}, {3.0f, 4.0f}, "sprites/tree.png"),
                   *m_sender),
              server::CommandResult::failure);
    EXPECT_EQ(read(createObject3DBytes({1.0f, 2.0f, 3.0f}, {4.0f, 5.0f, 6.0f},
                                       "models/house.obj"),
                   *m_sender),
              server::CommandResult::failure);
    EXPECT_EQ(read(createMoving2DBytes({1.0f, 2.0f}, {1.0f, 1.0f}, {1.0f, 0.0f}, 0.001f,
                                       MovementType::linear, ""),
                   *m_sender),
              server::CommandResult::failure);
    EXPECT_EQ(read(createMoving3DBytes({1.0f, 2.0f, 3.0f}, {1.0f, 1.0f, 1.0f},
                                       {1.0f, 0.0f, 0.0f}, 0.001f,
                                       MovementType::linear, ""),
                   *m_sender),
              server::CommandResult::failure);
    EXPECT_EQ(read(moveObject2DBytes(OBJECT_ID, {1.0f, 1.0f}), *m_sender),
              server::CommandResult::failure);
    EXPECT_EQ(read(moveObject3DBytes(OBJECT_ID, {1.0f, 1.0f, 1.0f}), *m_sender),
              server::CommandResult::failure);
    EXPECT_EQ(read(destroyObject2DBytes(OBJECT_ID), *m_sender), server::CommandResult::failure);
    EXPECT_EQ(read(destroyObject3DBytes(OBJECT_ID), *m_sender), server::CommandResult::failure);

    EXPECT_TRUE(room->getObjects2D().empty());
    EXPECT_TRUE(room->getObjects3D().empty());
    EXPECT_TRUE(targetMessages.empty());
}

TEST_F(GameplaySpecTest, ObjectMutationsRequirePerObjectAuthorization)
{
    setUpRoom();
    auto room = server::RoomStorage::getRoomById(ROOM_ID);
    room->setClientObjectCreationAllowed(true);
    room->addObject(Object2D(OBJECT_ID, {1, 2}, {1, 1}));
    room->addObject(Object3D(OBJECT_ID + 1, {1, 2, 3}, {1, 1, 1}));
    auto messages = receivedMessages(*m_target);
    const auto move2D = moveObject2DBytes(OBJECT_ID, {2, 0});
    const auto move3D = moveObject3DBytes(OBJECT_ID + 1, {2, 0, 0});
    const auto destroy2D = destroyObject2DBytes(OBJECT_ID);
    const auto destroy3D = destroyObject3DBytes(OBJECT_ID + 1);
    EXPECT_EQ(read(move2D, *m_sender), server::CommandResult::unauthorized);
    EXPECT_EQ(read(move3D, *m_sender), server::CommandResult::unauthorized);
    EXPECT_EQ(read(destroy2D, *m_sender), server::CommandResult::unauthorized);
    EXPECT_EQ(read(destroy3D, *m_sender), server::CommandResult::unauthorized);
    room->setObject2DMutationHandler(
            [](uint64_t playerId, uint64_t objectId, server::Room::ObjectMutation,
               const std::optional<Vector2f>&)
            { return playerId == SENDER_ID && objectId == OBJECT_ID; });
    room->setObject3DMutationHandler(
            [](uint64_t playerId, uint64_t objectId, server::Room::ObjectMutation,
               const std::optional<Vector3f>&)
            { return playerId == SENDER_ID && objectId == OBJECT_ID + 1; });
    EXPECT_EQ(read(move2D, *m_target), server::CommandResult::unauthorized);
    EXPECT_EQ(read(move3D, *m_target), server::CommandResult::unauthorized);
    EXPECT_EQ(read(destroy2D, *m_target), server::CommandResult::unauthorized);
    EXPECT_EQ(read(destroy3D, *m_target), server::CommandResult::unauthorized);
    EXPECT_FLOAT_EQ(room->getObjects2D()[0].getPosition().x, 1.0f);
    EXPECT_FLOAT_EQ(room->getObjects3D()[0].getPosition().x, 1.0f);
    EXPECT_TRUE(messages.empty());
    EXPECT_EQ(read(move2D, *m_sender), server::CommandResult::success);
    EXPECT_EQ(read(move3D, *m_sender), server::CommandResult::success);
    EXPECT_EQ(read(destroy2D, *m_sender), server::CommandResult::success);
    EXPECT_EQ(read(destroy3D, *m_sender), server::CommandResult::success);
    EXPECT_TRUE(room->getObjects2D().empty());
    EXPECT_TRUE(room->getObjects3D().empty());
}

TEST_F(GameplaySpecTest, ObjectCreationValidatesPayloadAndAllowsValidObjects)
{
    setUpRoom();
    allowClientObjects();
    auto room = server::RoomStorage::getRoomById(ROOM_ID);

    const Vector2f position2D(7.0f, 8.0f);
    const Vector2f dimensions2D(2.0f, 3.0f);
    const auto valid2D = createObject2DBytes(position2D, dimensions2D, "sprites/tree.png");
    auto truncated2D = valid2D;
    truncated2D.resize(3 + 15);

    EXPECT_EQ(read(truncated2D, *m_sender), server::CommandResult::invalid_input);
    EXPECT_EQ(read(createObject2DBytes({std::numeric_limits<float>::quiet_NaN(), 8.0f},
                                       dimensions2D, "sprites/tree.png"),
                   *m_sender),
              server::CommandResult::invalid_input);
    EXPECT_EQ(read(createObject2DBytes({1000000.0f, 8.0f}, dimensions2D, "sprites/tree.png"),
                   *m_sender),
              server::CommandResult::invalid_input);
    EXPECT_EQ(read(createObject2DBytes(position2D, {-1.0f, 3.0f}, "sprites/tree.png"),
                   *m_sender),
              server::CommandResult::invalid_input);
    EXPECT_EQ(read(createObject2DBytes(position2D, dimensions2D, "../secret"), *m_sender),
              server::CommandResult::invalid_input);
    EXPECT_EQ(read(createObject2DBytes(position2D, dimensions2D, "/tmp/file"), *m_sender),
              server::CommandResult::invalid_input);
    EXPECT_EQ(read(createObject2DBytes(position2D, dimensions2D, "sprites/"), *m_sender),
              server::CommandResult::invalid_input);
    EXPECT_TRUE(room->getObjects2D().empty());

    ASSERT_EQ(read(valid2D, *m_sender), server::CommandResult::success);
    ASSERT_EQ(room->getObjects2D().size(), 1);
    EXPECT_EQ(room->getObjects2D()[0].getFilepath(), "sprites/tree.png");

    const Vector3f position3D(1.0f, 2.0f, 3.0f);
    const Vector3f dimensions3D(4.0f, 5.0f, 6.0f);
    const auto valid3D = createObject3DBytes(position3D, dimensions3D, "models/house.obj");
    auto truncated3D = valid3D;
    truncated3D.resize(3 + 23);

    EXPECT_EQ(read(truncated3D, *m_sender), server::CommandResult::invalid_input);
    EXPECT_EQ(read(createObject3DBytes({1.0f, 2.0f, std::numeric_limits<float>::infinity()},
                                       dimensions3D, "models/house.obj"),
                   *m_sender),
              server::CommandResult::invalid_input);
    EXPECT_EQ(read(createObject3DBytes(position3D, {4.0f, 5.0f, 0.0f}, "models/house.obj"),
                   *m_sender),
              server::CommandResult::invalid_input);
    EXPECT_EQ(read(createObject3DBytes(position3D, dimensions3D, "models/../secret"),
                   *m_sender),
              server::CommandResult::invalid_input);
    EXPECT_TRUE(room->getObjects3D().empty());

    ASSERT_EQ(read(valid3D, *m_sender), server::CommandResult::success);
    ASSERT_EQ(room->getObjects3D().size(), 1);
    EXPECT_EQ(room->getObjects3D()[0].getFilepath(), "models/house.obj");
}

TEST_F(GameplaySpecTest, ObjectMoveRejectsNonFiniteAndClampsToWorldBounds)
{
    setUpRoom();
    allowClientObjects();
    auto room = server::RoomStorage::getRoomById(ROOM_ID);
    const auto& limits = server::GameplayLimits::get();

    room->addObject(Object2D(OBJECT_ID, Vector2f(1.0f, 2.0f), Vector2f(3.0f, 4.0f)));
    EXPECT_EQ(read(moveObject2DBytes(OBJECT_ID,
                                     {std::numeric_limits<float>::quiet_NaN(), 1.0f}),
                   *m_sender),
              server::CommandResult::invalid_input);
    EXPECT_FLOAT_EQ(room->getObjects2D()[0].getPosition().x, 1.0f);

    ASSERT_EQ(read(moveObject2DBytes(OBJECT_ID, {limits.getMaxHorizontalPosition() * 2.0f, 0.0f}),
                   *m_sender),
              server::CommandResult::success);
    EXPECT_FLOAT_EQ(room->getObjects2D()[0].getPosition().x,
                    limits.getMaxHorizontalPosition());

    room->addObject(Object3D(OBJECT_ID, Vector3f(1.0f, 2.0f, 3.0f), Vector3f(4.0f, 5.0f, 6.0f)));
    EXPECT_EQ(read(moveObject3DBytes(OBJECT_ID, {1.0f, 1.0f,
                                                 std::numeric_limits<float>::infinity()}),
                   *m_sender),
              server::CommandResult::invalid_input);
    EXPECT_FLOAT_EQ(room->getObjects3D()[0].getPosition().z, 3.0f);

    ASSERT_EQ(read(moveObject3DBytes(OBJECT_ID, {0.0f, limits.getMaxHeight() * 2.0f, 0.0f}),
                   *m_sender),
              server::CommandResult::success);
    EXPECT_FLOAT_EQ(room->getObjects3D()[0].getPosition().y, limits.getMaxHeight());
}

TEST_F(GameplaySpecTest, ObjectDestroyValidatesTheObjectId)
{
    setUpRoom();
    allowClientObjects();
    auto room = server::RoomStorage::getRoomById(ROOM_ID);

    auto truncated = destroyObject2DBytes(OBJECT_ID);
    truncated.resize(3 + 7);
    EXPECT_EQ(read(truncated, *m_sender), server::CommandResult::invalid_input);
    EXPECT_EQ(read(destroyObject2DBytes(OBJECT_ID), *m_sender),
              server::CommandResult::invalid_input);
    EXPECT_EQ(read(destroyObject3DBytes(OBJECT_ID), *m_sender),
              server::CommandResult::invalid_input);
}

TEST_F(GameplaySpecTest, MovingObjectCreationValidatesTimingAndMovement)
{
    setUpRoom();
    allowClientObjects();
    auto room = server::RoomStorage::getRoomById(ROOM_ID);
    const Vector2f start(1.0f, 2.0f);
    const Vector2f dimensions(1.0f, 1.0f);
    const Vector2f movement(1.0f, 0.0f);

    EXPECT_EQ(read(createMoving2DBytes(start, dimensions, movement, 0.0f,
                                       MovementType::linear, ""),
                   *m_sender),
              server::CommandResult::invalid_input);
    EXPECT_EQ(read(createMoving2DBytes(start, dimensions, movement, 0.251f,
                                       MovementType::linear, ""),
                   *m_sender),
              server::CommandResult::invalid_input);
    EXPECT_EQ(read(createMoving2DBytes(start, dimensions,
                                       {std::numeric_limits<float>::quiet_NaN(), 0.0f}, 0.1f,
                                       MovementType::linear, ""),
                   *m_sender),
              server::CommandResult::invalid_input);
    EXPECT_EQ(read(createMoving2DBytes(start, dimensions, movement, 0.1f,
                                       static_cast<MovementType>(99), ""),
                   *m_sender),
              server::CommandResult::invalid_input);
    EXPECT_EQ(read(createMoving2DBytes(start, dimensions, movement, 0.1f,
                                       MovementType::linear, "../secret"),
                   *m_sender),
              server::CommandResult::invalid_input);
    EXPECT_TRUE(room->getObjects2D().empty());
}

TEST_F(GameplaySpecTest, ObjectHandlersIgnoreMissingRooms)
{
    // The sender claims a room that is not stored on the server. None of these
    // commands may dereference a null room.
    m_sender->setRoomId(ROOM_ID);

    EXPECT_EQ(read(createObject2DBytes({1.0f, 2.0f}, {3.0f, 4.0f}, "sprites/tree.png"),
                   *m_sender),
              server::CommandResult::failure);
    EXPECT_EQ(read(createObject3DBytes({1.0f, 2.0f, 3.0f}, {4.0f, 5.0f, 6.0f},
                                       "models/house.obj"),
                   *m_sender),
              server::CommandResult::failure);
    EXPECT_EQ(read(createMoving2DBytes({1.0f, 2.0f}, {1.0f, 1.0f}, {1.0f, 0.0f}, 0.001f,
                                       MovementType::linear, ""),
                   *m_sender),
              server::CommandResult::failure);
    EXPECT_EQ(read(createMoving3DBytes({1.0f, 2.0f, 3.0f}, {1.0f, 1.0f, 1.0f},
                                       {1.0f, 0.0f, 0.0f}, 0.001f,
                                       MovementType::linear, ""),
                   *m_sender),
              server::CommandResult::failure);
    EXPECT_EQ(read(moveObject2DBytes(OBJECT_ID, {1.0f, 1.0f}), *m_sender),
              server::CommandResult::failure);
    EXPECT_EQ(read(moveObject3DBytes(OBJECT_ID, {1.0f, 1.0f, 1.0f}), *m_sender),
              server::CommandResult::failure);
    EXPECT_EQ(read(destroyObject2DBytes(OBJECT_ID), *m_sender), server::CommandResult::failure);
    EXPECT_EQ(read(destroyObject3DBytes(OBJECT_ID), *m_sender), server::CommandResult::failure);
}

// ---------------------------------------------------------------------------
// Movement function math
// ---------------------------------------------------------------------------

TEST(MovementFunctionTest, EasingIsQuadratic)
{
    EXPECT_DOUBLE_EQ(server::Movement::easing(0.0, 100.0), 0.0);
    EXPECT_DOUBLE_EQ(server::Movement::easing(0.5, 100.0), 25.0);
    EXPECT_DOUBLE_EQ(server::Movement::easing(1.0, 100.0), 100.0);
    EXPECT_DOUBLE_EQ(server::Movement::easing(0.5, 0.0), 0.0);
}

TEST(MovementFunctionTest, LinearScalesByProgress)
{
    EXPECT_DOUBLE_EQ(server::Movement::linear(0.0, 100.0), 0.0);
    EXPECT_DOUBLE_EQ(server::Movement::linear(0.5, 100.0), 50.0);
    EXPECT_DOUBLE_EQ(server::Movement::linear(1.0, 100.0), 100.0);
}

// ---------------------------------------------------------------------------
// Client-side parsing of shoot / respawn / leaderboard / moving objects
// ---------------------------------------------------------------------------

TEST(ClientGameplayParseTest, ParsesShootIntoDamageEvent)
{
    client::ClientConfig config;
    client::ClientAPI api(config);
    api.setClientId(SENDER_ID);

    boost::json::object json;
    json["command"] = "room";
    json["type"] = "player_3D";
    json["callback"] = 0;
    json["action"] = "shoot";
    json["room_id"] = ROOM_ID;
    json["client_id"] = SENDER_ID;
    json["target_id"] = TARGET_ID;
    json["damage"] = 25.5;
    json["new_health"] = 74.5;

    ASSERT_EQ(readClientMessage(api, json), client::ReadResult::success);

    auto events = api.consumeDamageEvents();
    ASSERT_EQ(events.size(), 1);
    EXPECT_EQ(events[0].target_id, TARGET_ID);
    EXPECT_FLOAT_EQ(events[0].damage, 25.5f);
    EXPECT_FLOAT_EQ(events[0].new_health, 74.5f);
}

TEST(ClientGameplayParseTest, ParsesRespawnIntoRespawnEvent)
{
    client::ClientConfig config;
    client::ClientAPI api(config);
    api.setClientId(SENDER_ID);

    boost::json::object json;
    json["command"] = "room";
    json["type"] = "player_3D";
    json["callback"] = 0;
    json["action"] = "respawn";
    json["room_id"] = ROOM_ID;
    json["client_id"] = SENDER_ID;
    json["target_id"] = TARGET_ID;
    json["x"] = 10.0;
    json["y"] = 0.0;
    json["z"] = 0.0;

    ASSERT_EQ(readClientMessage(api, json), client::ReadResult::success);

    auto events = api.consumeRespawnEvents();
    ASSERT_EQ(events.size(), 1);
    EXPECT_EQ(events[0].target_id, TARGET_ID);
}

TEST(ClientGameplayParseTest, ParsesLeaderboardEntries)
{
    client::ClientConfig config;
    client::ClientAPI api(config);
    api.setClientId(SENDER_ID);

    boost::json::object json;
    json["command"] = "room";
    json["type"] = "player_3D";
    json["callback"] = 0;
    json["action"] = "leaderboard";
    json["room_id"] = ROOM_ID;
    json["client_id"] = SENDER_ID;

    boost::json::array entries;
    boost::json::object killer;
    killer["id"] = SENDER_ID;
    killer["username"] = "shooters";
    killer["team"] = "Terrorist";
    killer["kills"] = 3;
    killer["deaths"] = 1;
    entries.emplace_back(std::move(killer));
    boost::json::object victim;
    victim["id"] = TARGET_ID;
    victim["username"] = "victims";
    victim["team"] = "Counter Terrorist";
    victim["kills"] = 1;
    victim["deaths"] = 4;
    entries.emplace_back(std::move(victim));
    json["entries"] = std::move(entries);

    ASSERT_EQ(readClientMessage(api, json), client::ReadResult::success);

    auto events = api.consumeLeaderboardEvents();
    ASSERT_EQ(events.size(), 1);
    ASSERT_EQ(events[0].entries.size(), 2);

    const auto& first = events[0].entries[0];
    EXPECT_EQ(first.id, SENDER_ID);
    EXPECT_EQ(first.username, "shooters");
    EXPECT_EQ(first.team, "Terrorist");
    EXPECT_EQ(first.kills, 3);
    EXPECT_EQ(first.deaths, 1);

    const auto& second = events[0].entries[1];
    EXPECT_EQ(second.id, TARGET_ID);
    EXPECT_EQ(second.username, "victims");
    EXPECT_EQ(second.team, "Counter Terrorist");
    EXPECT_EQ(second.kills, 1);
    EXPECT_EQ(second.deaths, 4);
}

TEST(ClientGameplayParseTest, ParsesCreateMovingObject2D)
{
    client::ClientConfig config;
    client::ClientAPI api(config);
    api.setClientId(SENDER_ID);

    ASSERT_EQ(readClientMessage(api, infoRoomsMessage()), client::ReadResult::success);

    boost::json::object json;
    json["command"] = "room";
    json["type"] = "object_2D";
    json["callback"] = 0;
    json["action"] = "create_moving";
    json["room_id"] = ROOM_ID;
    json["id"] = OBJECT_ID;
    json["x"] = 10.0;
    json["y"] = 20.0;
    json["width"] = 2.0;
    json["height"] = 3.0;
    json["filepath"] = "sprites/ball.png";

    ASSERT_EQ(readClientMessage(api, json), client::ReadResult::success);

    auto room = api.getRoom(ROOM_ID);
    ASSERT_NE(room, nullptr);
    ASSERT_EQ(room->getObjects2D().size(), 1);
    const auto& object = room->getObjects2D()[0];
    EXPECT_EQ(object.getId(), OBJECT_ID);
    EXPECT_FLOAT_EQ(object.getPosition().x, 10.0f);
    EXPECT_FLOAT_EQ(object.getPosition().y, 20.0f);
    EXPECT_FLOAT_EQ(object.getDimensions().x, 2.0f);
    EXPECT_FLOAT_EQ(object.getDimensions().y, 3.0f);
    EXPECT_EQ(object.getFilepath(), "sprites/ball.png");
}

TEST(ClientGameplayParseTest, ParsesCreateMovingObject3D)
{
    client::ClientConfig config;
    client::ClientAPI api(config);
    api.setClientId(SENDER_ID);

    ASSERT_EQ(readClientMessage(api, infoRoomsMessage()), client::ReadResult::success);

    boost::json::object json;
    json["command"] = "room";
    json["type"] = "object_3D";
    json["callback"] = 0;
    json["action"] = "create_moving";
    json["room_id"] = ROOM_ID;
    json["id"] = OBJECT_ID;
    json["x"] = 1.0;
    json["y"] = 2.0;
    json["z"] = 3.0;
    json["w"] = 4.0;
    json["h"] = 5.0;
    json["d"] = 6.0;
    json["filepath"] = "models/crate.obj";

    ASSERT_EQ(readClientMessage(api, json), client::ReadResult::success);

    auto snapshots = api.getRemoteObjects3DSnapshot(ROOM_ID);
    ASSERT_EQ(snapshots.size(), 1);
    EXPECT_EQ(snapshots[0].id, OBJECT_ID);
    EXPECT_FLOAT_EQ(snapshots[0].x, 1.0f);
    EXPECT_FLOAT_EQ(snapshots[0].y, 2.0f);
    EXPECT_FLOAT_EQ(snapshots[0].z, 3.0f);
    EXPECT_FLOAT_EQ(snapshots[0].w, 4.0f);
    EXPECT_FLOAT_EQ(snapshots[0].h, 5.0f);
    EXPECT_FLOAT_EQ(snapshots[0].d, 6.0f);
}

TEST(ClientGameplayParseTest, ParsesCreateMovingObject2DUpdate)
{
    client::ClientConfig config;
    client::ClientAPI api(config);
    api.setClientId(SENDER_ID);

    ASSERT_EQ(readClientMessage(api, infoRoomsMessage()), client::ReadResult::success);

    // Seed a moving object with the server's create broadcast.
    boost::json::object create;
    create["command"] = "room";
    create["type"] = "object_2D";
    create["callback"] = 0;
    create["action"] = "create_moving";
    create["room_id"] = ROOM_ID;
    create["createMovingType"] = "create";
    create["id"] = OBJECT_ID;
    create["x"] = 0.0;
    create["y"] = 0.0;
    create["width"] = 2.0;
    create["height"] = 3.0;
    create["filepath"] = "sprites/ball.png";
    ASSERT_EQ(readClientMessage(api, create), client::ReadResult::success);

    auto room = api.getRoom(ROOM_ID);
    ASSERT_NE(room, nullptr);
    ASSERT_EQ(room->getObjects2D().size(), 1);

    // A movement update reuses the same id/x/y keys; it must move the existing
    // object instead of creating a new one.
    boost::json::object update;
    update["command"] = "room";
    update["type"] = "object_2D";
    update["callback"] = 0;
    update["action"] = "create_moving";
    update["room_id"] = ROOM_ID;
    update["createMovingType"] = "update";
    update["id"] = OBJECT_ID;
    update["x"] = 7.0;
    update["y"] = 8.0;
    ASSERT_EQ(readClientMessage(api, update), client::ReadResult::success);

    // Room accessors return owned snapshots, so re-fetch after each update.
    room = api.getRoom(ROOM_ID);
    ASSERT_NE(room, nullptr);
    ASSERT_EQ(room->getObjects2D().size(), 1);
    const auto& object = room->getObjects2D()[0];
    EXPECT_EQ(object.getId(), OBJECT_ID);
    EXPECT_FLOAT_EQ(object.getPosition().x, 7.0f);
    EXPECT_FLOAT_EQ(object.getPosition().y, 8.0f);
    // An update must not clobber the object's dimensions or filepath.
    EXPECT_FLOAT_EQ(object.getDimensions().x, 2.0f);
    EXPECT_FLOAT_EQ(object.getDimensions().y, 3.0f);
    EXPECT_EQ(object.getFilepath(), "sprites/ball.png");
}

TEST(ClientGameplayParseTest, ParsesCreateMovingObject3DUpdate)
{
    client::ClientConfig config;
    client::ClientAPI api(config);
    api.setClientId(SENDER_ID);

    ASSERT_EQ(readClientMessage(api, infoRoomsMessage()), client::ReadResult::success);

    boost::json::object create;
    create["command"] = "room";
    create["type"] = "object_3D";
    create["callback"] = 0;
    create["action"] = "create_moving";
    create["room_id"] = ROOM_ID;
    create["createMovingType"] = "create";
    create["id"] = OBJECT_ID;
    create["x"] = 0.0;
    create["y"] = 0.0;
    create["z"] = 0.0;
    create["w"] = 4.0;
    create["h"] = 5.0;
    create["d"] = 6.0;
    create["filepath"] = "models/crate.obj";
    ASSERT_EQ(readClientMessage(api, create), client::ReadResult::success);

    boost::json::object update;
    update["command"] = "room";
    update["type"] = "object_3D";
    update["callback"] = 0;
    update["action"] = "create_moving";
    update["room_id"] = ROOM_ID;
    update["createMovingType"] = "update";
    update["id"] = OBJECT_ID;
    update["x"] = 9.0;
    update["y"] = 10.0;
    update["z"] = 11.0;
    ASSERT_EQ(readClientMessage(api, update), client::ReadResult::success);

    auto snapshots = api.getRemoteObjects3DSnapshot(ROOM_ID);
    ASSERT_EQ(snapshots.size(), 1);
    EXPECT_EQ(snapshots[0].id, OBJECT_ID);
    EXPECT_FLOAT_EQ(snapshots[0].x, 9.0f);
    EXPECT_FLOAT_EQ(snapshots[0].y, 10.0f);
    EXPECT_FLOAT_EQ(snapshots[0].z, 11.0f);
    // An update must not clobber the object's dimensions.
    EXPECT_FLOAT_EQ(snapshots[0].w, 4.0f);
    EXPECT_FLOAT_EQ(snapshots[0].h, 5.0f);
    EXPECT_FLOAT_EQ(snapshots[0].d, 6.0f);
}

TEST(ClientGameplayParseTest, ParsesObject2DCreateDestroyMove)
{
    client::ClientConfig config;
    client::ClientAPI api(config);
    api.setClientId(SENDER_ID);

    ASSERT_EQ(readClientMessage(api, infoRoomsMessage()), client::ReadResult::success);

    // Creating a static object adds it to the local room.
    boost::json::object create;
    create["command"] = "room";
    create["type"] = "object_2D";
    create["callback"] = 0;
    create["action"] = "create";
    create["room_id"] = ROOM_ID;
    create["id"] = OBJECT_ID;
    create["x"] = 1.0;
    create["y"] = 2.0;
    create["width"] = 3.0;
    create["height"] = 4.0;
    create["filepath"] = "sprites/tree.png";

    ASSERT_EQ(readClientMessage(api, create), client::ReadResult::success);

    auto room = api.getRoom(ROOM_ID);
    ASSERT_NE(room, nullptr);
    ASSERT_EQ(room->getObjects2D().size(), 1);
    EXPECT_EQ(room->getObjects2D()[0].getId(), OBJECT_ID);
    EXPECT_EQ(room->getObjects2D()[0].getFilepath(), "sprites/tree.png");

    // A move action updates the object position.
    boost::json::object move;
    move["command"] = "room";
    move["type"] = "object_2D";
    move["callback"] = 0;
    move["action"] = "move";
    move["room_id"] = ROOM_ID;
    move["id"] = OBJECT_ID;
    move["x"] = 10.0;
    move["y"] = 20.0;

    ASSERT_EQ(readClientMessage(api, move), client::ReadResult::success);
    room = api.getRoom(ROOM_ID);
    ASSERT_NE(room, nullptr);
    EXPECT_FLOAT_EQ(room->getObjects2D()[0].getPosition().x, 10.0f);
    EXPECT_FLOAT_EQ(room->getObjects2D()[0].getPosition().y, 20.0f);

    // A destroy action removes the object again.
    boost::json::object destroy;
    destroy["command"] = "room";
    destroy["type"] = "object_2D";
    destroy["callback"] = 0;
    destroy["action"] = "destroy";
    destroy["room_id"] = ROOM_ID;
    destroy["id"] = OBJECT_ID;

    ASSERT_EQ(readClientMessage(api, destroy), client::ReadResult::success);
    room = api.getRoom(ROOM_ID);
    ASSERT_NE(room, nullptr);
    EXPECT_TRUE(room->getObjects2D().empty());
}

TEST(ClientGameplayParseTest, ParsesObject3DCreateDestroyMove)
{
    client::ClientConfig config;
    client::ClientAPI api(config);
    api.setClientId(SENDER_ID);

    ASSERT_EQ(readClientMessage(api, infoRoomsMessage()), client::ReadResult::success);

    boost::json::object create;
    create["command"] = "room";
    create["type"] = "object_3D";
    create["callback"] = 0;
    create["action"] = "create";
    create["room_id"] = ROOM_ID;
    create["id"] = OBJECT_ID;
    create["x"] = 1.0;
    create["y"] = 2.0;
    create["z"] = 3.0;
    create["w"] = 4.0;
    create["h"] = 5.0;
    create["d"] = 6.0;
    create["filepath"] = "models/house.obj";

    ASSERT_EQ(readClientMessage(api, create), client::ReadResult::success);

    auto snapshots = api.getRemoteObjects3DSnapshot(ROOM_ID);
    ASSERT_EQ(snapshots.size(), 1);
    EXPECT_EQ(snapshots[0].id, OBJECT_ID);

    boost::json::object move;
    move["command"] = "room";
    move["type"] = "object_3D";
    move["callback"] = 0;
    move["action"] = "move";
    move["room_id"] = ROOM_ID;
    move["id"] = OBJECT_ID;
    move["x"] = 10.0;
    move["y"] = 20.0;
    move["z"] = 30.0;

    ASSERT_EQ(readClientMessage(api, move), client::ReadResult::success);
    auto moved = api.getRemoteObjects3DSnapshot(ROOM_ID);
    ASSERT_EQ(moved.size(), 1);
    EXPECT_FLOAT_EQ(moved[0].x, 10.0f);
    EXPECT_FLOAT_EQ(moved[0].y, 20.0f);
    EXPECT_FLOAT_EQ(moved[0].z, 30.0f);

    boost::json::object destroy;
    destroy["command"] = "room";
    destroy["type"] = "object_3D";
    destroy["callback"] = 0;
    destroy["action"] = "destroy";
    destroy["room_id"] = ROOM_ID;
    destroy["id"] = OBJECT_ID;

    ASSERT_EQ(readClientMessage(api, destroy), client::ReadResult::success);
    EXPECT_TRUE(api.getRemoteObjects3DSnapshot(ROOM_ID).empty());
}

TEST(ClientGameplayParseTest, ParsesPlayer3DDimensions)
{
    client::ClientConfig config;
    client::ClientAPI api(config);
    api.setClientId(SENDER_ID);

    // The room already reports the remote player as a member.
    ASSERT_EQ(readClientMessage(api, infoRoomsWithClientsMessage({TARGET_ID})), client::ReadResult::success);

    boost::json::object json;
    json["command"] = "room";
    json["type"] = "player_3D";
    json["callback"] = 0;
    json["action"] = "dimensions";
    json["room_id"] = ROOM_ID;
    json["client_id"] = TARGET_ID;
    json["x"] = 2.0;
    json["y"] = 4.0;
    json["z"] = 6.0;

    ASSERT_EQ(readClientMessage(api, json), client::ReadResult::success);

    auto players = api.getRemotePlayersSnapshot(ROOM_ID, SENDER_ID);
    ASSERT_EQ(players.size(), 1);
    EXPECT_EQ(players[0].id, TARGET_ID);
    EXPECT_FLOAT_EQ(players[0].w, 2.0f);
    EXPECT_FLOAT_EQ(players[0].h, 4.0f);
    EXPECT_FLOAT_EQ(players[0].d, 6.0f);
}

TEST(ClientGameplayParseTest, ParsesPlayer2DPositionAndDimension)
{
    client::ClientConfig config;
    client::ClientAPI api(config);
    api.setClientId(SENDER_ID);

    ASSERT_EQ(readClientMessage(api, infoRoomsWithClientsMessage({TARGET_ID})), client::ReadResult::success);

    boost::json::object position;
    position["command"] = "room";
    position["type"] = "player_2D";
    position["callback"] = 0;
    position["action"] = "position";
    position["room_id"] = ROOM_ID;
    position["client_id"] = TARGET_ID;
    position["x"] = 15.0;
    position["y"] = 25.0;

    ASSERT_EQ(readClientMessage(api, position), client::ReadResult::success);

    auto room = api.getRoom(ROOM_ID);
    ASSERT_NE(room, nullptr);
    auto& clients = room->getClients();
    ASSERT_EQ(clients.size(), 1);
    EXPECT_EQ(clients[0].getId(), TARGET_ID);
    EXPECT_FLOAT_EQ(clients[0].getObject2D().getPosition().x, 15.0f);
    EXPECT_FLOAT_EQ(clients[0].getObject2D().getPosition().y, 25.0f);

    boost::json::object dimension;
    dimension["command"] = "room";
    dimension["type"] = "player_2D";
    dimension["callback"] = 0;
    dimension["action"] = "dimension";
    dimension["room_id"] = ROOM_ID;
    dimension["client_id"] = TARGET_ID;
    dimension["x"] = 3.0;
    dimension["y"] = 5.0;

    ASSERT_EQ(readClientMessage(api, dimension), client::ReadResult::success);
    room = api.getRoom(ROOM_ID);
    ASSERT_NE(room, nullptr);
    auto& updatedClients = room->getClients();
    ASSERT_EQ(updatedClients.size(), 1);
    EXPECT_FLOAT_EQ(updatedClients[0].getObject2D().getDimensions().x, 3.0f);
    EXPECT_FLOAT_EQ(updatedClients[0].getObject2D().getDimensions().y, 5.0f);
}

// ---------------------------------------------------------------------------
// Packet wire formats
// ---------------------------------------------------------------------------

TEST(GameplayPacketWireFormatTest, Shoot)
{
    client::ClientConfig config;
    client::ClientAPI api(config);
    api.setClientId(1);

    auto bytes = client::Packet::Room::Player3D::shoot(api, TARGET_ID, 25.0f);
    ASSERT_EQ(bytes.size(), 16 + 3 + 8 + 4);
    EXPECT_EQ(bytes[16], static_cast<uint8_t>(CommandType::room));
    EXPECT_EQ(bytes[17], static_cast<uint8_t>(RoomCommandType::Root::player_3D));
    EXPECT_EQ(bytes[18], static_cast<uint8_t>(RoomCommandType::PlayerType::shoot));

    nx_data targetBytes(bytes.begin() + 19, bytes.begin() + 27);
    EXPECT_EQ(Util::uint64FromFront(targetBytes), TARGET_ID);
    nx_data damageBytes(bytes.begin() + 27, bytes.begin() + 31);
    EXPECT_FLOAT_EQ(Util::floatFromFront(damageBytes), 25.0f);
}

TEST(GameplayPacketWireFormatTest, SetTeam)
{
    client::ClientConfig config;
    client::ClientAPI api(config);
    api.setClientId(1);

    auto bytes = client::Packet::Room::Player3D::setTeam(api, "Terrorist");
    ASSERT_EQ(bytes.size(), 16 + 3 + 9);
    EXPECT_EQ(bytes[16], static_cast<uint8_t>(CommandType::room));
    EXPECT_EQ(bytes[17], static_cast<uint8_t>(RoomCommandType::Root::player_3D));
    EXPECT_EQ(bytes[18], static_cast<uint8_t>(RoomCommandType::PlayerType::set_team));
    ASSERT_GE(bytes.size(), 16 + 3 + 9);
    EXPECT_EQ(bytes[19], 'T');
    EXPECT_EQ(bytes[27], 't');
}

TEST(GameplayPacketWireFormatTest, CreateMoving2D)
{
    client::ClientConfig config;
    client::ClientAPI api(config);
    api.setClientId(1);

    const Vector2f start(1.0f, 2.0f);
    const Vector2f dims(3.0f, 4.0f);
    const Vector2f movement(5.0f, 6.0f);
    auto bytes = client::Packet::Room::Object2D::createMoving(api, start, dims, movement, 0.016f,
                                                              MovementType::eased, "a.png");
    ASSERT_EQ(bytes.size(), 16 + 3 + 8 + 8 + 8 + 4 + 1 + 5);
    EXPECT_EQ(bytes[16], static_cast<uint8_t>(CommandType::room));
    EXPECT_EQ(bytes[17], static_cast<uint8_t>(RoomCommandType::Root::object_2D));
    EXPECT_EQ(bytes[18], static_cast<uint8_t>(RoomCommandType::ObjectType::create_moving));

    // Decode the payload the same way the server command does.
    nx_data commandBytes(bytes.begin() + 16, bytes.end());
    auto payload = Util::removeAmountOfBytesFromVector(commandBytes, 3);
    auto startPos = Util::vector2fFromFront(payload);
    payload = Util::removeAmountOfBytesFromVector(payload, 8);
    auto dimsPos = Util::vector2fFromFront(payload);
    payload = Util::removeAmountOfBytesFromVector(payload, 8);
    auto movePos = Util::vector2fFromFront(payload);
    payload = Util::removeAmountOfBytesFromVector(payload, 8);
    auto delta = Util::floatFromFront(payload);
    EXPECT_FLOAT_EQ(startPos.x, start.x);
    EXPECT_FLOAT_EQ(startPos.y, start.y);
    EXPECT_FLOAT_EQ(dimsPos.x, dims.x);
    EXPECT_FLOAT_EQ(dimsPos.y, dims.y);
    EXPECT_FLOAT_EQ(movePos.x, movement.x);
    EXPECT_FLOAT_EQ(movePos.y, movement.y);
    EXPECT_FLOAT_EQ(delta, 0.016f);
    EXPECT_EQ(payload[4], static_cast<uint8_t>(MovementType::eased));
}

TEST(GameplayPacketWireFormatTest, CreateMoving3D)
{
    client::ClientConfig config;
    client::ClientAPI api(config);
    api.setClientId(1);

    const Vector3f start(1.0f, 2.0f, 3.0f);
    const Vector3f dims(4.0f, 5.0f, 6.0f);
    const Vector3f movement(7.0f, 8.0f, 9.0f);
    auto bytes = client::Packet::Room::Object3D::createMoving(api, start, dims, movement, 0.033f,
                                                              MovementType::linear, "b.obj");
    ASSERT_EQ(bytes.size(), 16 + 3 + 12 + 12 + 12 + 4 + 1 + 5);
    EXPECT_EQ(bytes[16], static_cast<uint8_t>(CommandType::room));
    EXPECT_EQ(bytes[17], static_cast<uint8_t>(RoomCommandType::Root::object_3D));
    EXPECT_EQ(bytes[18], static_cast<uint8_t>(RoomCommandType::ObjectType::create_moving));

    nx_data commandBytes(bytes.begin() + 16, bytes.end());
    auto payload = Util::removeAmountOfBytesFromVector(commandBytes, 3);
    auto startPos = Util::vector3fFromFront(payload);
    payload = Util::removeAmountOfBytesFromVector(payload, 12);
    auto dimsPos = Util::vector3fFromFront(payload);
    payload = Util::removeAmountOfBytesFromVector(payload, 12);
    auto movePos = Util::vector3fFromFront(payload);
    payload = Util::removeAmountOfBytesFromVector(payload, 12);
    auto delta = Util::floatFromFront(payload);
    EXPECT_FLOAT_EQ(startPos.x, start.x);
    EXPECT_FLOAT_EQ(startPos.y, start.y);
    EXPECT_FLOAT_EQ(startPos.z, start.z);
    EXPECT_FLOAT_EQ(dimsPos.x, dims.x);
    EXPECT_FLOAT_EQ(dimsPos.y, dims.y);
    EXPECT_FLOAT_EQ(dimsPos.z, dims.z);
    EXPECT_FLOAT_EQ(movePos.x, movement.x);
    EXPECT_FLOAT_EQ(movePos.y, movement.y);
    EXPECT_FLOAT_EQ(movePos.z, movement.z);
    EXPECT_FLOAT_EQ(delta, 0.033f);
    EXPECT_EQ(payload[4], static_cast<uint8_t>(MovementType::linear));
}

TEST(GameplayPacketWireFormatTest, Player3DPositionAndDimension)
{
    client::ClientConfig config;
    client::ClientAPI api(config);
    api.setClientId(1);

    const Vector3f vector(1.0f, 2.0f, 3.0f);

    auto position = client::Packet::Room::Player3D::position(api, vector);
    ASSERT_EQ(position.size(), 16 + 3 + 12);
    EXPECT_EQ(position[16], static_cast<uint8_t>(CommandType::room));
    EXPECT_EQ(position[17], static_cast<uint8_t>(RoomCommandType::Root::player_3D));
    EXPECT_EQ(position[18], static_cast<uint8_t>(RoomCommandType::PlayerType::position));
    nx_data cmdBytes(position.begin() + 16, position.end());
    auto payload = Util::removeAmountOfBytesFromVector(cmdBytes, 3);
    auto parsed = Util::vector3fFromFront(payload);
    EXPECT_FLOAT_EQ(parsed.x, vector.x);
    EXPECT_FLOAT_EQ(parsed.y, vector.y);
    EXPECT_FLOAT_EQ(parsed.z, vector.z);

    auto positionWithYaw = client::Packet::Room::Player3D::position(api, vector, 1.25f);
    ASSERT_EQ(positionWithYaw.size(), 16 + 3 + 16);
    nx_data yawBytes(positionWithYaw.begin() + 16 + 3 + 12, positionWithYaw.end());
    EXPECT_FLOAT_EQ(Util::floatFromFront(yawBytes), 1.25f);

    auto dimension = client::Packet::Room::Player3D::dimension(api, vector);
    ASSERT_EQ(dimension.size(), 16 + 3 + 12);
    EXPECT_EQ(dimension[16], static_cast<uint8_t>(CommandType::room));
    EXPECT_EQ(dimension[17], static_cast<uint8_t>(RoomCommandType::Root::player_3D));
    EXPECT_EQ(dimension[18], static_cast<uint8_t>(RoomCommandType::PlayerType::dimension));

    auto movementWithYaw = client::Packet::Room::Player3D::movement(api, vector, 0.02f, -0.75f);
    ASSERT_EQ(movementWithYaw.size(), 16 + 3 + 20);
    nx_data movementYawBytes(movementWithYaw.begin() + 16 + 3 + 16,
                             movementWithYaw.end());
    EXPECT_FLOAT_EQ(Util::floatFromFront(movementYawBytes), -0.75f);
}

TEST(GameplayPacketWireFormatTest, Player2DPositionAndDimension)
{
    client::ClientConfig config;
    client::ClientAPI api(config);
    api.setClientId(1);

    const Vector2f vector(1.0f, 2.0f);

    auto position = client::Packet::Room::Player2D::position(api, vector);
    ASSERT_EQ(position.size(), 16 + 3 + 8);
    EXPECT_EQ(position[16], static_cast<uint8_t>(CommandType::room));
    EXPECT_EQ(position[17], static_cast<uint8_t>(RoomCommandType::Root::player_2D));
    EXPECT_EQ(position[18], static_cast<uint8_t>(RoomCommandType::PlayerType::position));
    nx_data cmdBytes(position.begin() + 16, position.end());
    auto payload = Util::removeAmountOfBytesFromVector(cmdBytes, 3);
    auto parsed = Util::vector2fFromFront(payload);
    EXPECT_FLOAT_EQ(parsed.x, vector.x);
    EXPECT_FLOAT_EQ(parsed.y, vector.y);

    auto dimension = client::Packet::Room::Player2D::dimension(api, vector);
    ASSERT_EQ(dimension.size(), 16 + 3 + 8);
    EXPECT_EQ(dimension[16], static_cast<uint8_t>(CommandType::room));
    EXPECT_EQ(dimension[17], static_cast<uint8_t>(RoomCommandType::Root::player_2D));
    EXPECT_EQ(dimension[18], static_cast<uint8_t>(RoomCommandType::PlayerType::dimension));
}

TEST(GameplayPacketWireFormatTest, Object2DCreateDestroyMove)
{
    client::ClientConfig config;
    client::ClientAPI api(config);
    api.setClientId(1);

    const Vector2f position(1.0f, 2.0f);
    const Vector2f dimensions(3.0f, 4.0f);

    auto create = client::Packet::Room::Object2D::create(api, position, dimensions, "a.png");
    ASSERT_EQ(create.size(), 16 + 3 + 8 + 8 + 5);
    EXPECT_EQ(create[16], static_cast<uint8_t>(CommandType::room));
    EXPECT_EQ(create[17], static_cast<uint8_t>(RoomCommandType::Root::object_2D));
    EXPECT_EQ(create[18], static_cast<uint8_t>(RoomCommandType::ObjectType::create));
    nx_data cmdBytes(create.begin() + 16, create.end());
    auto payload = Util::removeAmountOfBytesFromVector(cmdBytes, 3);
    auto parsedPos = Util::vector2fFromFront(payload);
    payload = Util::removeAmountOfBytesFromVector(payload, 8);
    auto parsedDims = Util::vector2fFromFront(payload);
    EXPECT_FLOAT_EQ(parsedPos.x, position.x);
    EXPECT_FLOAT_EQ(parsedPos.y, position.y);
    EXPECT_FLOAT_EQ(parsedDims.x, dimensions.x);
    EXPECT_FLOAT_EQ(parsedDims.y, dimensions.y);

    auto destroy = client::Packet::Room::Object2D::destroy(api, OBJECT_ID);
    ASSERT_EQ(destroy.size(), 16 + 3 + 8);
    EXPECT_EQ(destroy[18], static_cast<uint8_t>(RoomCommandType::ObjectType::destroy));
    nx_data destroyCmd(destroy.begin() + 16, destroy.end());
    auto destroyPayload = Util::removeAmountOfBytesFromVector(destroyCmd, 3);
    EXPECT_EQ(Util::uint64FromFront(destroyPayload), OBJECT_ID);

    auto move = client::Packet::Room::Object2D::move(api, OBJECT_ID, Vector2f(5.0f, 6.0f));
    ASSERT_EQ(move.size(), 16 + 3 + 8 + 8);
    EXPECT_EQ(move[18], static_cast<uint8_t>(RoomCommandType::ObjectType::move));
    nx_data moveCmd(move.begin() + 16, move.end());
    auto movePayload = Util::removeAmountOfBytesFromVector(moveCmd, 3);
    EXPECT_EQ(Util::uint64FromFront(movePayload), OBJECT_ID);
    auto parsedMove = Util::vector2fFromFront(Util::removeAmountOfBytesFromVector(movePayload, 8));
    EXPECT_FLOAT_EQ(parsedMove.x, 5.0f);
    EXPECT_FLOAT_EQ(parsedMove.y, 6.0f);
}

TEST(GameplayPacketWireFormatTest, Object3DCreateDestroyMove)
{
    client::ClientConfig config;
    client::ClientAPI api(config);
    api.setClientId(1);

    const Vector3f position(1.0f, 2.0f, 3.0f);
    const Vector3f dimensions(4.0f, 5.0f, 6.0f);

    auto create = client::Packet::Room::Object3D::create(api, position, dimensions, "c.obj");
    ASSERT_EQ(create.size(), 16 + 3 + 12 + 12 + 5);
    EXPECT_EQ(create[16], static_cast<uint8_t>(CommandType::room));
    EXPECT_EQ(create[17], static_cast<uint8_t>(RoomCommandType::Root::object_3D));
    EXPECT_EQ(create[18], static_cast<uint8_t>(RoomCommandType::ObjectType::create));
    nx_data cmdBytes(create.begin() + 16, create.end());
    auto payload = Util::removeAmountOfBytesFromVector(cmdBytes, 3);
    auto parsedPos = Util::vector3fFromFront(payload);
    payload = Util::removeAmountOfBytesFromVector(payload, 12);
    auto parsedDims = Util::vector3fFromFront(payload);
    EXPECT_FLOAT_EQ(parsedPos.x, position.x);
    EXPECT_FLOAT_EQ(parsedPos.y, position.y);
    EXPECT_FLOAT_EQ(parsedPos.z, position.z);
    EXPECT_FLOAT_EQ(parsedDims.x, dimensions.x);
    EXPECT_FLOAT_EQ(parsedDims.y, dimensions.y);
    EXPECT_FLOAT_EQ(parsedDims.z, dimensions.z);

    auto destroy = client::Packet::Room::Object3D::destroy(api, OBJECT_ID);
    ASSERT_EQ(destroy.size(), 16 + 3 + 8);
    EXPECT_EQ(destroy[18], static_cast<uint8_t>(RoomCommandType::ObjectType::destroy));
    nx_data destroyCmd(destroy.begin() + 16, destroy.end());
    auto destroyPayload = Util::removeAmountOfBytesFromVector(destroyCmd, 3);
    EXPECT_EQ(Util::uint64FromFront(destroyPayload), OBJECT_ID);

    auto move = client::Packet::Room::Object3D::move(api, OBJECT_ID, Vector3f(5.0f, 6.0f, 7.0f));
    ASSERT_EQ(move.size(), 16 + 3 + 8 + 12);
    EXPECT_EQ(move[18], static_cast<uint8_t>(RoomCommandType::ObjectType::move));
    nx_data moveCmd(move.begin() + 16, move.end());
    auto movePayload = Util::removeAmountOfBytesFromVector(moveCmd, 3);
    EXPECT_EQ(Util::uint64FromFront(movePayload), OBJECT_ID);
    auto parsedMove = Util::vector3fFromFront(Util::removeAmountOfBytesFromVector(movePayload, 8));
    EXPECT_FLOAT_EQ(parsedMove.x, 5.0f);
    EXPECT_FLOAT_EQ(parsedMove.y, 6.0f);
    EXPECT_FLOAT_EQ(parsedMove.z, 7.0f);
}

} // namespace
