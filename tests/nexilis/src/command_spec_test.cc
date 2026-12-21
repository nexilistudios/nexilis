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
#include <nexilis/command_spec.hh>
#include <nexilis/room_command_type.hh>
#include <nexilis/server/client_storage.hh>
#include <nexilis/server/room_storage.hh>
#include <nexilis/util.hh>

#include <boost/json/serialize.hpp>

#include <chrono>
#include <cstring>
#include <memory>
#include <stdexcept>
#include <string_view>
#include <thread>

using namespace nexilis;

TEST(ClientDataTest, TokenRemainsUsableAfterMove)
{
    client::ClientAPI::ClientData source;
    const std::string firstToken = "first";
    source.setUdpToken(firstToken);
    EXPECT_EQ(source.getUdpToken(), firstToken);
    EXPECT_EQ(source.nextMessageId(), 1);

    client::ClientAPI::ClientData moved(std::move(source));
    EXPECT_EQ(moved.getUdpToken(), firstToken);
    EXPECT_EQ(moved.nextMessageId(), 3);

    source.setUdpToken("second");
    EXPECT_EQ(source.getUdpToken(), "second");

    client::ClientAPI::ClientData assigned;
    assigned = std::move(moved);
    EXPECT_EQ(assigned.getUdpToken(), firstToken);
    EXPECT_EQ(assigned.nextMessageId(), 5);

    moved.setUdpToken("third");
    EXPECT_EQ(moved.getUdpToken(), "third");
}

class CommandSpecTest : public ::testing::Test
{
protected:
    CommandSpec spec;

    void SetUp() override
    {
        // These tests exercise the rest of the room command path, so opt in to
        // client room creation explicitly. Dedicated tests below cover the
        // default-deny behavior.
        server::RoomStorage::setClientCreationHandler(
                [](const server::User&, const RoomData&)
                { return true; });

        // Room creation acknowledges the action by sending a message back to
        // the client; give the test user a no-op send callback so the dispatch
        // does not fail with failed_room_send.
        spec.user.setBoostTCPSend([](const nx_data&) {});

        auto userPtr = std::make_unique<server::User>(spec.user.getId(), spec.user.getIPAddress());
        server::ClientStorage::add(std::move(userPtr));
    }

    void TearDown() override
    {
        server::ClientStorage::clear();
        server::RoomStorage::setClientCreationHandler({});
        server::RoomStorage::clear();
    }
};

class SendTestProtocol : public NXProtocol
{
public:
    explicit SendTestProtocol(Type type)
        : m_type(type)
    {
    }

    void start() override
    {
    }
    void stop() override
    {
    }
    Type getType() override
    {
        return m_type;
    }

private:
    Type m_type;
};

TEST(CommandSendTest, DoesNotDowngradeFailedTcpSendToOtherTransport)
{
    server::User user(1, "test-address");
    SendTestProtocol tcp(NXProtocol::Type::BOOST_TCP_SERVER);
    unsigned udpSends = 0;
    unsigned plaintextTcpSends = 0;
    user.setBoostUDPSend([&](const nx_data&)
                         { ++udpSends; });
    user.setInetTCPSend([&](const nx_data&)
                        { ++plaintextTcpSends; });

    EXPECT_FALSE(server::Command::sendMessageToClient({1}, user, tcp));
    user.setBoostTCPSend([](const nx_data&)
                         { throw std::runtime_error("closed"); });
    EXPECT_THROW(server::Command::sendMessageToClient({2}, user, tcp), std::runtime_error);
    EXPECT_EQ(udpSends, 0);
    EXPECT_EQ(plaintextTcpSends, 0);

    user.setBoostTCPSend([](const nx_data&) {});
    EXPECT_TRUE(server::Command::sendMessageToClient({3}, user, tcp));
    EXPECT_EQ(udpSends, 0);
    EXPECT_EQ(plaintextTcpSends, 0);
}

TEST(CommandSendTest, UsesOnlyTheRequestTransport)
{
    server::User user(1, "test-address");
    SendTestProtocol udp(NXProtocol::Type::BOOST_UDP_SERVER);
    unsigned tcpSends = 0;
    unsigned udpSends = 0;
    user.setBoostTCPSend([&](const nx_data&)
                         { ++tcpSends; });
    user.setBoostUDPSend([&](const nx_data&)
                         { ++udpSends; });

    EXPECT_TRUE(server::Command::sendMessageToClient({1}, user, udp));
    EXPECT_EQ(udpSends, 1);
    EXPECT_EQ(tcpSends, 0);
}

TEST_F(CommandSpecTest, Constructs)
{
    EXPECT_EQ(spec.user.getId(), 1);
    EXPECT_EQ(spec.user.getUsername(), "");
    EXPECT_EQ(spec.protocol.getType(), NXProtocol::Type::BOOST_TCP_SERVER);
}

TEST_F(CommandSpecTest, ArgsHelper)
{
    const nx_data data = {0x00, 0x00, 0x01, 'a'};
    auto da = spec.args(data, 7);

    EXPECT_EQ(da.getUser().getId(), 1);
    EXPECT_EQ(da.getMessageId(), 7);
    EXPECT_EQ(da.getData().size(), data.size());
    EXPECT_EQ(da.getData()[3], 'a');
}

TEST_F(CommandSpecTest, PacketWireFormat)
{
    nexilis::client::ClientConfig config;
    nexilis::client::ClientAPI api(config);
    auto bytes = client::Packet::Set::General::username(api, "abc");

    ASSERT_GE(bytes.size(), 6);
    EXPECT_EQ(bytes[0], static_cast<uint8_t>(CommandType::setting));
    EXPECT_EQ(bytes[1], 0);
    EXPECT_EQ(bytes[2], 1);
    EXPECT_EQ(bytes[3], 'a');
    EXPECT_EQ(bytes[4], 'b');
    EXPECT_EQ(bytes[5], 'c');
}

TEST_F(CommandSpecTest, SetUsernameFromRawBytes)
{
    nx_data bytes = {0x00, 0x00, 0x01};
    const char* name = "test_user";
    bytes.insert(bytes.end(), name, name + std::strlen(name));

    EXPECT_EQ(spec.read(bytes), server::CommandResult::success);
}

TEST_F(CommandSpecTest, UsernameLengthIsBoundedBeforeMutationOrSend)
{
    auto client = server::ClientStorage::getClientById(spec.user.getId());
    client->setUsername("old");
    unsigned sends = 0;
    spec.user.setBoostTCPSend([&](const nx_data&)
                              { ++sends; });
    auto request = [](std::size_t length)
    {
        nx_data bytes{0, 0, 1};
        bytes.insert(bytes.end(), length, 'a');
        return bytes;
    };
    EXPECT_EQ(spec.read(request(65)), server::CommandResult::invalid_input);
    EXPECT_EQ(client->getUsername(), "old");
    EXPECT_EQ(sends, 0);
    EXPECT_EQ(spec.read(request(64)), server::CommandResult::success);
    spec.command.getServerConfig().getRoomLimits().setMaxUsernameLength(4);
    EXPECT_EQ(spec.read(request(5)), server::CommandResult::invalid_input);
    EXPECT_EQ(spec.read(request(4)), server::CommandResult::success);
    spec.command.getServerConfig().getRoomLimits().setMaxUsernameLength(0);
    EXPECT_EQ(spec.read(request(0)), server::CommandResult::invalid_input);
}

TEST_F(CommandSpecTest, RejectsControlAndEmptyUsernamesBeforeMutationOrSend)
{
    auto client = server::ClientStorage::getClientById(spec.user.getId());
    ASSERT_NE(client, nullptr);
    client->setUsername("old");
    unsigned sends = 0;
    spec.user.setBoostTCPSend([&](const nx_data&)
                              { ++sends; });

    auto request = [](const std::string& name)
    {
        nx_data bytes{0, 0, 1};
        bytes.insert(bytes.end(), name.begin(), name.end());
        return bytes;
    };

    EXPECT_EQ(spec.read({0, 0, 1}), server::CommandResult::invalid_input);
    EXPECT_EQ(spec.read(request(std::string("a\0b", 3))), server::CommandResult::invalid_input);
    EXPECT_EQ(spec.read(request("bad\nname")), server::CommandResult::invalid_input);
    EXPECT_EQ(client->getUsername(), "old");
    EXPECT_EQ(sends, 0u);

    EXPECT_EQ(spec.read(request("good_name")), server::CommandResult::success);
    EXPECT_EQ(client->getUsername(), "good_name");
    EXPECT_EQ(sends, 1u);
}

TEST_F(CommandSpecTest, DefaultUsernamePolicyRejectsReservedAndDuplicateNames)
{
    auto& limits = spec.command.getServerConfig().getRoomLimits();
    EXPECT_TRUE(limits.areUsernamesUnique());
    const auto& reserved = limits.getReservedUsernames();
    EXPECT_EQ(reserved.count("admin"), 1u);
    EXPECT_EQ(reserved.count("server"), 1u);
    EXPECT_EQ(reserved.count("system"), 1u);

    auto client = server::ClientStorage::getClientById(spec.user.getId());
    ASSERT_NE(client, nullptr);
    client->setUsername("start");
    unsigned sends = 0;
    spec.user.setBoostTCPSend([&](const nx_data&)
                              { ++sends; });

    auto request = [](const std::string& name)
    {
        nx_data bytes{0, 0, 1};
        bytes.insert(bytes.end(), name.begin(), name.end());
        return bytes;
    };

    EXPECT_EQ(spec.read(request("ADMIN")), server::CommandResult::unauthorized);
    EXPECT_EQ(spec.read(request("Server")), server::CommandResult::unauthorized);
    EXPECT_EQ(spec.read(request("system")), server::CommandResult::unauthorized);

    auto other = std::make_shared<server::User>(2, "other-address");
    other->setUsername("Taken");
    ASSERT_TRUE(server::ClientStorage::add(other));
    EXPECT_EQ(spec.read(request("taken")), server::CommandResult::unauthorized);

    EXPECT_EQ(client->getUsername(), "start");
    EXPECT_EQ(sends, 0u);

    EXPECT_EQ(spec.read(request("unique_name")), server::CommandResult::success);
    EXPECT_EQ(client->getUsername(), "unique_name");
    EXPECT_EQ(sends, 1u);
}

TEST_F(CommandSpecTest, UsernamePolicyCanAllowDuplicatesWhenExplicitlyRelaxed)
{
    auto& limits = spec.command.getServerConfig().getRoomLimits();
    limits.setUsernamesUnique(false);
    limits.setReservedUsernames({});

    auto client = server::ClientStorage::getClientById(spec.user.getId());
    ASSERT_NE(client, nullptr);
    client->setUsername("start");

    auto other = std::make_shared<server::User>(2, "other-address");
    other->setUsername("Taken");
    ASSERT_TRUE(server::ClientStorage::add(other));

    auto request = [](const std::string& name)
    {
        nx_data bytes{0, 0, 1};
        bytes.insert(bytes.end(), name.begin(), name.end());
        return bytes;
    };

    EXPECT_EQ(spec.read(request("admin")), server::CommandResult::success);
    EXPECT_EQ(spec.read(request("taken")), server::CommandResult::success);
    EXPECT_EQ(client->getUsername(), "taken");
}

TEST_F(CommandSpecTest, ReservedAndDuplicateUsernamesAreRejectedWhenConfigured)
{
    auto& limits = spec.command.getServerConfig().getRoomLimits();
    limits.setReservedUsernames({"Admin"});
    limits.setUsernamesUnique(true);

    auto client = server::ClientStorage::getClientById(spec.user.getId());
    ASSERT_NE(client, nullptr);
    client->setUsername("start");
    unsigned sends = 0;
    spec.user.setBoostTCPSend([&](const nx_data&)
                              { ++sends; });

    auto other = std::make_shared<server::User>(2, "other-address");
    other->setUsername("Taken");
    ASSERT_TRUE(server::ClientStorage::add(other));

    auto request = [](const std::string& name)
    {
        nx_data bytes{0, 0, 1};
        bytes.insert(bytes.end(), name.begin(), name.end());
        return bytes;
    };

    EXPECT_EQ(spec.read(request("admin")), server::CommandResult::unauthorized);
    EXPECT_EQ(spec.read(request("Admin")), server::CommandResult::unauthorized);
    EXPECT_EQ(spec.read(request("taken")), server::CommandResult::unauthorized);
    EXPECT_EQ(client->getUsername(), "start");
    EXPECT_EQ(sends, 0u);

    // Reusing the client's own name is still allowed.
    EXPECT_EQ(spec.read(request("start")), server::CommandResult::success);
    EXPECT_EQ(sends, 1u);
}

TEST_F(CommandSpecTest, UsernameValidatorReceivesAccountId)
{
    auto& limits = spec.command.getServerConfig().getRoomLimits();
    limits.setUsernameValidator([](std::string_view username, std::string_view accountId)
                                { return accountId == "alice" && username == "alice-play"; });

    auto user = std::make_shared<server::User>(3, "validated-address", "alice");
    user->setBoostTCPSend([](const nx_data&) {});
    ASSERT_TRUE(server::ClientStorage::add(user));
    server::Command command(spec.command.getServerConfig());

    auto request = [](const std::string& name)
    {
        nx_data bytes{0, 0, 1};
        bytes.insert(bytes.end(), name.begin(), name.end());
        return bytes;
    };

    EXPECT_EQ(command.read(request("wrong"), *user, spec.protocol, 1),
              server::CommandResult::unauthorized);
    EXPECT_TRUE(user->getUsername().empty());
    EXPECT_EQ(command.read(request("alice-play"), *user, spec.protocol, 2),
              server::CommandResult::success);
    EXPECT_EQ(user->getUsername(), "alice-play");
}

TEST_F(CommandSpecTest, RejectsCommandsWithoutTwoRequiredBytes)
{
    EXPECT_EQ(spec.read({}), server::CommandResult::invalid_input);
    EXPECT_EQ(spec.read({static_cast<uint8_t>(CommandType::setting)}),
              server::CommandResult::invalid_input);
}

TEST_F(CommandSpecTest, MissingOptionalCommandLevelsDoNotDispatch)
{
    EXPECT_EQ(spec.read({static_cast<uint8_t>(CommandType::setting), 0}),
              server::CommandResult::not_found);
    EXPECT_EQ(spec.read({static_cast<uint8_t>(CommandType::setting), 0, 255}),
              server::CommandResult::not_found);
    EXPECT_EQ(spec.read({static_cast<uint8_t>(CommandType::setting), 1, 0, 0}),
              server::CommandResult::unimplemented);
}

TEST_F(CommandSpecTest, SetUsernameViaPacketApi)
{
    nexilis::client::ClientConfig config;
    nexilis::client::ClientAPI api(config);
    auto bytes = client::Packet::Set::General::username(api, "packet_user");
    EXPECT_EQ(spec.read(bytes), server::CommandResult::success);
}

TEST_F(CommandSpecTest, SetUsernameMultipleTimes)
{
    for (int i = 0; i < 3; i++)
    {
        nx_data bytes = {0x00, 0x00, 0x01};
        bytes.push_back('a' + i);
        EXPECT_EQ(spec.read(bytes), server::CommandResult::success);
    }
}

TEST_F(CommandSpecTest, SetClientIdFailsWithoutRoot)
{
    nx_data bytes = {0x00, 0x00, 0x00, 0x2A, 0x00, 0x00, 0x00,
                     0x00, 0x00, 0x00, 0x00};
    EXPECT_EQ(spec.read(bytes), server::CommandResult::unauthorized);
}

TEST_F(CommandSpecTest, UndefinedCommandTypeReturnsError)
{
    // CommandType::undefined (8) explicitly returns CommandResult::error.
    nx_data bytes = {0x08, 0x00, 0x00, 0x00};
    EXPECT_EQ(spec.read(bytes), server::CommandResult::error);
}

TEST_F(CommandSpecTest, PacketAndCommandsAreDifferentTypes)
{
    EXPECT_FALSE((std::is_same_v<client::Packet, server::Commands>));
}

TEST_F(CommandSpecTest, ServerCommandResultEnum)
{
    EXPECT_TRUE(server::checkResult(server::CommandResult::success));
    EXPECT_FALSE(server::checkResult(server::CommandResult::failure));
    EXPECT_FALSE(server::checkResult(server::CommandResult::error));
}

namespace
{
constexpr uint64_t OVERLAP_ROOM_ID = 4242;

server::Room makeOverlapRoom(uint64_t creatorId = 1)
{
    RoomData roomData(creatorId, "overlap_room", OVERLAP_ROOM_ID, RoomData::Context::_3D);
    return server::Room(roomData);
}

/// Room create bytes: room, management, create, context, max size, name.
nx_data roomCreateBytes(const std::string& name)
{
    nx_data bytes = {static_cast<uint8_t>(CommandType::room),
                     static_cast<uint8_t>(RoomCommandType::Root::management),
                     static_cast<uint8_t>(RoomCommandType::Management::create),
                     0};
    auto maxSize = Util::convertToByteVector(static_cast<uint16_t>(30));
    bytes.insert(bytes.end(), maxSize.begin(), maxSize.end());
    bytes.insert(bytes.end(), name.begin(), name.end());
    return bytes;
}

/// Room remove bytes: room, management, remove, room id.
nx_data roomRemoveBytes(uint64_t roomId)
{
    nx_data bytes = {static_cast<uint8_t>(CommandType::room),
                     static_cast<uint8_t>(RoomCommandType::Root::management),
                     static_cast<uint8_t>(RoomCommandType::Management::remove)};
    auto idBytes = Util::convertToByteVector(roomId);
    bytes.insert(bytes.end(), idBytes.begin(), idBytes.end());
    return bytes;
}

/// Movement command bytes: room, player_3D, movement, Vector3f, delta.
nx_data player3dMovementBytes(Vector3f movement, float delta)
{
    nx_data bytes = {static_cast<uint8_t>(CommandType::room),
                     static_cast<uint8_t>(RoomCommandType::Root::player_3D),
                     static_cast<uint8_t>(RoomCommandType::PlayerType::movement)};
    auto movementBytes = Util::convertToByteVector(movement);
    bytes.insert(bytes.end(), movementBytes.begin(), movementBytes.end());
    auto deltaBytes = Util::convertToByteVector(delta);
    bytes.insert(bytes.end(), deltaBytes.begin(), deltaBytes.end());
    return bytes;
}
} // namespace

TEST_F(CommandSpecTest, RoomOverlapAllowedByDefaultAndSurvivesMove)
{
    auto room = makeOverlapRoom();
    EXPECT_TRUE(room.isOverlappingAllowed());

    room.setOverlappingAllowed(false);
    room.setClientRoomRemovalAllowed(true);
    room.setLegacyClientMovementAllowed(true);
    server::Room movedRoom(std::move(room));
    EXPECT_FALSE(movedRoom.isOverlappingAllowed());
    EXPECT_TRUE(movedRoom.isClientRoomRemovalAllowed());
    EXPECT_TRUE(movedRoom.isLegacyClientMovementAllowed());

    movedRoom.setOverlappingAllowed(true);
    server::Room assignedRoom(makeOverlapRoom());
    assignedRoom = std::move(movedRoom);
    EXPECT_TRUE(assignedRoom.isOverlappingAllowed());
    EXPECT_TRUE(assignedRoom.isClientRoomRemovalAllowed());
    EXPECT_TRUE(assignedRoom.isLegacyClientMovementAllowed());
}

TEST_F(CommandSpecTest, SetOverlapRequiresRoomMembership)
{
    nx_data bytes = {0x02, 0x00, 0x04, 0x00};
    EXPECT_EQ(spec.read(bytes), server::CommandResult::error);
}

TEST_F(CommandSpecTest, SetOverlapUpdatesRoomViaRawBytes)
{
    auto room = makeOverlapRoom();
    room.joinRoom(spec.user.getId());
    server::RoomStorage::add(std::move(room));
    spec.user.setRoomId(OVERLAP_ROOM_ID);

    nx_data allow = {0x02, 0x00, 0x04, 0x01};
    EXPECT_EQ(spec.read(allow), server::CommandResult::success);
    EXPECT_TRUE(server::RoomStorage::getRoomById(OVERLAP_ROOM_ID)->isOverlappingAllowed());

    nx_data disallow = {0x02, 0x00, 0x04, 0x00};
    EXPECT_EQ(spec.read(disallow), server::CommandResult::success);
    EXPECT_FALSE(server::RoomStorage::getRoomById(OVERLAP_ROOM_ID)->isOverlappingAllowed());
}

TEST_F(CommandSpecTest, SetOverlapRejectsNonCreator)
{
    auto room = makeOverlapRoom(2);
    room.joinRoom(spec.user.getId());
    server::RoomStorage::add(std::move(room));
    spec.user.setRoomId(OVERLAP_ROOM_ID);

    nx_data disallow = {0x02, 0x00, 0x04, 0x00};
    EXPECT_EQ(spec.read(disallow), server::CommandResult::unauthorized);
    EXPECT_TRUE(server::RoomStorage::getRoomById(OVERLAP_ROOM_ID)->isOverlappingAllowed());
}

TEST_F(CommandSpecTest, RoomRemovalIsDisabledByDefault)
{
    auto room = makeOverlapRoom();
    room.joinRoom(spec.user.getId());
    server::RoomStorage::add(std::move(room));
    spec.user.setRoomId(OVERLAP_ROOM_ID);

    EXPECT_EQ(spec.read(roomRemoveBytes(OVERLAP_ROOM_ID)),
              server::CommandResult::unauthorized);
    EXPECT_TRUE(server::RoomStorage::contains(OVERLAP_ROOM_ID));
}

TEST_F(CommandSpecTest, RoomRemovalRejectsShortPayload)
{
    nx_data bytes = {0x02, 0x00, 0x03, 0x01, 0x02};
    EXPECT_EQ(spec.read(bytes), server::CommandResult::invalid_input);
}

TEST_F(CommandSpecTest, RoomRemovalWorksWhenRoomOptsIn)
{
    auto room = makeOverlapRoom();
    room.setClientRoomRemovalAllowed(true);
    room.joinRoom(spec.user.getId());
    server::RoomStorage::add(std::move(room));
    spec.user.setRoomId(OVERLAP_ROOM_ID);

    EXPECT_EQ(spec.read(roomRemoveBytes(OVERLAP_ROOM_ID)),
              server::CommandResult::success);
    EXPECT_FALSE(server::RoomStorage::contains(OVERLAP_ROOM_ID));
}

TEST_F(CommandSpecTest, RoomRemovalNotifiesPeersAcrossTransportsAndClearsClientCache)
{
    auto room = makeOverlapRoom();
    room.setClientRoomRemovalAllowed(true);
    room.joinRoom(spec.user.getId());
    room.joinRoom(2);
    room.joinRoom(3);
    ASSERT_TRUE(server::RoomStorage::add(std::move(room)));
    spec.user.setRoomId(OVERLAP_ROOM_ID);

    std::vector<nx_data> peerMessages;
    auto peer = std::make_shared<server::User>(2, "127.0.0.2");
    peer->setRoomId(OVERLAP_ROOM_ID);
    peer->setBoostTCPSend([&](const nx_data& message)
                          { peerMessages.push_back(message); });
    std::vector<nx_data> unusedPeerUdpMessages;
    peer->setBoostUDPSend([&](const nx_data& message)
                          { unusedPeerUdpMessages.push_back(message); });
    ASSERT_TRUE(server::ClientStorage::add(peer));

    std::vector<nx_data> udpPeerMessages;
    auto udpPeer = std::make_shared<server::User>(3, "127.0.0.3");
    udpPeer->setRoomId(OVERLAP_ROOM_ID);
    udpPeer->setBoostUDPSend([&](const nx_data& message)
                             { udpPeerMessages.push_back(message); });
    ASSERT_TRUE(server::ClientStorage::add(udpPeer));

    std::vector<nx_data> actorUdpMessages;
    spec.user.setBoostUDPSend([&](const nx_data& message)
                              { actorUdpMessages.push_back(message); });

    client::ClientAPI peerApi(client::ClientConfig{});
    peerApi.setClientId(2);
    peerApi.setRoomId(OVERLAP_ROOM_ID);
    boost::json::object create{{"command", "room"}, {"type", "management"}, {"action", "create"}, {"room_id", OVERLAP_ROOM_ID}, {"client_id", 1}, {"room_name", "overlap_room"}, {"room_context", 1}, {"callback", 0}};
    client::ClientAPI udpPeerApi(client::ClientConfig{});
    udpPeerApi.setClientId(3);
    udpPeerApi.setRoomId(OVERLAP_ROOM_ID);
    auto deliver = [&](client::ClientAPI& api, const boost::json::object& message)
    {
        auto json = boost::json::serialize(message);
        nx_data bytes(json.begin(), json.end());
        bytes.push_back('\n');
        return api.readMessage(bytes);
    };
    ASSERT_EQ(deliver(peerApi, create), client::ReadResult::success);
    ASSERT_EQ(deliver(udpPeerApi, create), client::ReadResult::success);
    create["action"] = "join";
    create["client_id"] = 2;
    ASSERT_EQ(deliver(peerApi, create), client::ReadResult::success);
    create["client_id"] = 3;
    ASSERT_EQ(deliver(udpPeerApi, create), client::ReadResult::success);
    ASSERT_TRUE(peerApi.clientInRoom());
    ASSERT_TRUE(udpPeerApi.clientInRoom());

    EXPECT_EQ(spec.read(roomRemoveBytes(OVERLAP_ROOM_ID), 17),
              server::CommandResult::success);
    EXPECT_FALSE(server::RoomStorage::contains(OVERLAP_ROOM_ID));
    EXPECT_EQ(spec.user.getRoomId(), 0);
    EXPECT_EQ(peer->getRoomId(), 0);
    EXPECT_EQ(udpPeer->getRoomId(), 0);
    ASSERT_EQ(peerMessages.size(), 1);
    ASSERT_EQ(udpPeerMessages.size(), 1);
    EXPECT_TRUE(unusedPeerUdpMessages.empty());
    EXPECT_TRUE(actorUdpMessages.empty());
    EXPECT_EQ(peerApi.readMessage(peerMessages.front()), client::ReadResult::success);
    EXPECT_EQ(udpPeerApi.readMessage(udpPeerMessages.front()), client::ReadResult::success);
    EXPECT_FALSE(peerApi.clientInRoom());
    EXPECT_FALSE(udpPeerApi.clientInRoom());
    EXPECT_EQ(peerApi.getCurrentRoomId(), 0);
    EXPECT_TRUE(peerApi.getActiveRooms().empty());
    EXPECT_EQ(peerApi.getRoom(OVERLAP_ROOM_ID), nullptr);
    EXPECT_EQ(udpPeerApi.getCurrentRoomId(), 0);
    EXPECT_TRUE(udpPeerApi.getActiveRooms().empty());
}

TEST_F(CommandSpecTest, RoomRemovalClearsMembershipAfterNotificationFailure)
{
    auto room = makeOverlapRoom();
    room.setClientRoomRemovalAllowed(true);
    room.joinRoom(spec.user.getId());
    room.joinRoom(2);
    room.joinRoom(3);
    ASSERT_TRUE(server::RoomStorage::add(std::move(room)));
    spec.user.setRoomId(OVERLAP_ROOM_ID);

    auto failingPeer = std::make_shared<server::User>(2, "127.0.0.2");
    failingPeer->setRoomId(OVERLAP_ROOM_ID);
    failingPeer->setBoostUDPSend([](const nx_data&)
                                 { throw std::runtime_error("send failed"); });
    ASSERT_TRUE(server::ClientStorage::add(failingPeer));

    auto otherPeer = std::make_shared<server::User>(3, "127.0.0.3");
    otherPeer->setRoomId(OVERLAP_ROOM_ID);
    std::vector<nx_data> received;
    otherPeer->setBoostTCPSend([&](const nx_data& data)
                               { received.push_back(data); });
    ASSERT_TRUE(server::ClientStorage::add(otherPeer));

    EXPECT_EQ(spec.read(roomRemoveBytes(OVERLAP_ROOM_ID)), server::CommandResult::success);
    EXPECT_FALSE(server::RoomStorage::contains(OVERLAP_ROOM_ID));
    EXPECT_EQ(spec.user.getRoomId(), 0);
    EXPECT_EQ(failingPeer->getRoomId(), 0);
    EXPECT_EQ(otherPeer->getRoomId(), 0);
    EXPECT_EQ(received.size(), 1u);
}

TEST_F(CommandSpecTest, RoomCreationRejectsTruncatedAndOversizedRequests)
{
    unsigned sends = 0;
    spec.user.setBoostTCPSend([&](const nx_data&)
                              { ++sends; });
    const auto valid = roomCreateBytes("room");
    // Complete command bytes, followed by zero through three payload bytes.
    // A three-byte payload has context/capacity but no room name.
    for (std::size_t size = 3; size <= 6; ++size)
    {
        auto truncated = valid;
        truncated.resize(size);
        EXPECT_EQ(spec.read(truncated), server::CommandResult::invalid_input);
    }
    EXPECT_EQ(spec.read(roomCreateBytes(std::string(65, 'a'))),
              server::CommandResult::invalid_input);
    EXPECT_EQ(server::RoomStorage::getRoomCount(), 0);
    EXPECT_EQ(sends, 0);
}

TEST_F(CommandSpecTest, RoomCreationValidatesContextAndCapacity)
{
    auto invalidContext = roomCreateBytes("room");
    invalidContext[3] = 2;
    EXPECT_EQ(spec.read(invalidContext), server::CommandResult::invalid_input);
    for (uint16_t capacity : {uint16_t{0}, uint16_t{65}})
    {
        auto bytes = roomCreateBytes("room");
        auto encoded = Util::convertToByteVector(capacity);
        bytes[4] = encoded[0];
        bytes[5] = encoded[1];
        EXPECT_EQ(spec.read(bytes), server::CommandResult::invalid_input);
    }
    EXPECT_EQ(spec.read(roomCreateBytes(" ")), server::CommandResult::invalid_input);
    EXPECT_EQ(server::RoomStorage::getRoomCount(), 0);
}

TEST_F(CommandSpecTest, RoomCreationRequiresApplicationAuthorization)
{
    server::RoomStorage::setClientCreationHandler({});
    EXPECT_EQ(spec.read(roomCreateBytes("denied")), server::CommandResult::unauthorized);
    EXPECT_EQ(server::RoomStorage::getRoomCount(), 0);

    server::RoomStorage::setClientCreationHandler(
            [](const server::User&, const RoomData& data)
            { return data.getName() == "allowed"; });
    EXPECT_EQ(spec.read(roomCreateBytes("denied")), server::CommandResult::unauthorized);
    EXPECT_EQ(spec.read(roomCreateBytes("allowed")), server::CommandResult::success);
    EXPECT_EQ(server::RoomStorage::getRoomCount(), 1);

    server::RoomStorage::setClientCreationHandler(
            [](const server::User&, const RoomData&) -> bool
            { throw std::runtime_error("policy failure"); });
    EXPECT_EQ(spec.read(roomCreateBytes("throws")), server::CommandResult::unauthorized);
    EXPECT_EQ(server::RoomStorage::getRoomCount(), 1);
}

TEST_F(CommandSpecTest, RoomCreationAcceptsNameAndCapacityBoundaries)
{
    for (uint16_t capacity : {uint16_t{1}, uint16_t{64}})
    {
        const std::string name(capacity, 'a');
        auto bytes = roomCreateBytes(name);
        auto encoded = Util::convertToByteVector(capacity);
        bytes[4] = encoded[0];
        bytes[5] = encoded[1];
        bytes[3] = capacity == 1 ? 0 : 1; // both valid room contexts
        ASSERT_EQ(spec.read(bytes), server::CommandResult::success);
        const auto rooms = server::RoomStorage::getAllRooms();
        ASSERT_FALSE(rooms.empty());
        const auto& room = rooms.back();
        EXPECT_EQ(room->getName(), name);
        EXPECT_EQ(room->getMaxSize(), capacity);
        EXPECT_EQ(static_cast<uint8_t>(room->getContext()), bytes[3]);
    }
    EXPECT_EQ(server::RoomStorage::getRoomCount(), 2);
}

TEST_F(CommandSpecTest, DispatchContainsMalformedCommandExceptionsAndContinues)
{
    const nx_data truncatedJoin{static_cast<uint8_t>(CommandType::room),
                                static_cast<uint8_t>(RoomCommandType::Root::management),
                                static_cast<uint8_t>(RoomCommandType::Management::join)};
    EXPECT_EQ(spec.read(truncatedJoin), server::CommandResult::error);
    EXPECT_EQ(spec.read(roomCreateBytes("after_error")), server::CommandResult::success);
}

TEST_F(CommandSpecTest, DispatchContainsStandardAndUnknownCallbackExceptions)
{
    spec.user.setBoostTCPSend([](const nx_data&)
                              { throw std::runtime_error("send callback failed"); });
    EXPECT_EQ(spec.read(roomCreateBytes("standard")), server::CommandResult::error);

    spec.user.setBoostTCPSend([](const nx_data&)
                              { throw 42; });
    EXPECT_EQ(spec.read(roomCreateBytes("unknown")), server::CommandResult::error);

    spec.user.setBoostTCPSend([](const nx_data&) {});
    EXPECT_EQ(spec.read(roomCreateBytes("recovered")), server::CommandResult::success);
}

TEST_F(CommandSpecTest, RawCommandDispatchContainsExceptions)
{
    spec.user.setBoostTCPSend([](const nx_data&)
                              { throw 42; });
    const auto bytes = roomCreateBytes("raw");
    EXPECT_EQ(spec.command.read(reinterpret_cast<const char*>(bytes.data()), bytes.size(),
                                spec.user, spec.protocol, 1),
              server::CommandResult::error);
}

TEST_F(CommandSpecTest, RoomCreationRejectsWhenServerLimitReached)
{
    server::RoomStorage::add(makeOverlapRoom());
    auto& limits = spec.command.getServerConfig().getRoomLimits();
    limits.setMaxRooms(1);

    EXPECT_EQ(spec.read(roomCreateBytes("extra")), server::CommandResult::failure);
    EXPECT_EQ(server::RoomStorage::getRoomCount(), 1);

    limits.setMaxRooms(2);
    EXPECT_EQ(spec.read(roomCreateBytes("extra")), server::CommandResult::success);
    EXPECT_EQ(server::RoomStorage::getRoomCount(), 2);
}

TEST_F(CommandSpecTest, RoomCreationRejectsWhenClientLimitReached)
{
    server::RoomStorage::add(makeOverlapRoom());
    auto& limits = spec.command.getServerConfig().getRoomLimits();
    limits.setMaxRooms(10);
    limits.setMaxRoomsPerClient(1);

    EXPECT_EQ(spec.read(roomCreateBytes("extra")), server::CommandResult::failure);
    EXPECT_EQ(server::RoomStorage::getRoomCount(), 1);

    limits.setMaxRoomsPerClient(2);
    EXPECT_EQ(spec.read(roomCreateBytes("extra")), server::CommandResult::success);
    EXPECT_EQ(server::RoomStorage::getRoomCount(), 2);
}

TEST_F(CommandSpecTest, SetOverlapWireFormatFromPacketApi)
{
    client::ClientConfig config;
    client::ClientAPI api(config);
    api.setClientId(1);

    auto bytes = client::Packet::Room::Management::setOverlap(api, false);
    ASSERT_EQ(bytes.size(), 16 + 3 + 1); // client+message ids + header + payload
    EXPECT_EQ(bytes[16], static_cast<uint8_t>(CommandType::room));
    EXPECT_EQ(bytes[17], static_cast<uint8_t>(RoomCommandType::Root::management));
    EXPECT_EQ(bytes[18], static_cast<uint8_t>(RoomCommandType::Management::set_overlap));
    EXPECT_EQ(bytes[19], 0);
}

TEST_F(CommandSpecTest, Player3DMovementBlockedWhenOverlappingDisabled)
{
    auto room = makeOverlapRoom();
    room.setLegacyClientMovementAllowed(true);
    room.joinRoom(spec.user.getId());

    auto otherPtr = std::make_unique<server::User>(2, "127.0.0.2");
    otherPtr->setRoomId(OVERLAP_ROOM_ID);
    otherPtr->getObject3D().setPosition(Vector3f(0.5f, 0.5f, 0.5f));
    server::ClientStorage::add(std::move(otherPtr));

    room.joinRoom(2);
    server::RoomStorage::add(std::move(room));
    spec.user.setRoomId(OVERLAP_ROOM_ID);

    // Disable overlapping via the management message.
    nx_data disallow = {0x02, 0x00, 0x04, 0x00};
    ASSERT_EQ(spec.read(disallow), server::CommandResult::success);

    // Both clients are within each other's bounding boxes, so the whole
    // movement stays inside the other client: nothing may go through.
    float delta = 0.05f;
    ASSERT_EQ(spec.read(player3dMovementBytes(Vector3f(0.4f, 0.f, 0.f), delta)),
              server::CommandResult::success);
    auto pos = spec.user.getObject3D().getPosition();
    EXPECT_FLOAT_EQ(pos.x, 0.0f);
    EXPECT_FLOAT_EQ(pos.y, 0.0f);
    EXPECT_FLOAT_EQ(pos.z, 0.0f);

    // Allow overlapping again: the same movement now goes through.
    nx_data allow = {0x02, 0x00, 0x04, 0x01};
    ASSERT_EQ(spec.read(allow), server::CommandResult::success);

    ASSERT_EQ(spec.read(player3dMovementBytes(Vector3f(0.4f, 0.f, 0.f), delta)),
              server::CommandResult::success);
    pos = spec.user.getObject3D().getPosition();
    EXPECT_GT(pos.x, 0.0f);
}
