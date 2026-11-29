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

#include "../test_ports.hh"
#include <nexilis/client/client_api.hh>
#include <nexilis/client/packet.hh>
#include <nexilis/client/protocol/nxboost/tcp_client.hh>
#include <nexilis/logger/log.hh>
#include <nexilis/protocol_manager.hh>
#include <nexilis/server/protocol/nxboost/tcp_server.hh>
#include <nexilis/server/room_storage.hh>
#include <nexilis/tls.hh>

#include <chrono>
#include <cstdlib>
#include <iostream>
#include <string>
#include <thread>
#include <vector>

namespace
{

template <typename Predicate>
bool waitFor(Predicate&& predicate,
             std::chrono::milliseconds timeout = std::chrono::seconds(10))
{
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (!predicate() && std::chrono::steady_clock::now() < deadline)
    {
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
    return predicate();
}

/// Print all room messages that have not been shown yet.
void printNewMessages(nexilis::client::ClientAPI& api, uint64_t room_id,
                      const std::string& listener, std::size_t& printed)
{
    auto room = api.getRoom(room_id);
    if (!room)
    {
        return;
    }

    const auto count = room->getMessages().size();
    for (; printed < count; ++printed)
    {
        const auto& message = room->getMessages()[printed];
        const auto* sender = message.getClient();
        const auto& name = sender ? sender->getUsername() : std::string("unknown");
        std::cout << "[" << listener << " heard " << name << "] " << message.getPayload() << std::endl;
    }
}

} // namespace

int main(int argc, char** argv)
{
    useTestPortsIfRequested(argc, argv);
    nexilis::Log::startConsoleDebugging();

    nexilis::ProtocolManager protocol_manager;

    // TLS mode accepts clients without an application password.
    const auto identity = nexilis::tls::generateSelfSignedIdentity();
    if (identity.publicKeySha256.empty())
        return EXIT_FAILURE;
    nexilis::server::ServerConfig settings;
    settings.setMode(nexilis::server::AuthenticationMode::tls);
    settings.setTlsIdentity(identity.certificatePem, identity.privateKeyPem);

    // Rooms stay private. This demo lets clients create rooms, but the server
    // admits each guest before the client may discover or join the room.
    // Broadcasts stay player-authored text, never server commands.
    nexilis::server::RoomStorage::setClientCreationHandler(
            [](const nexilis::server::User&, const nexilis::RoomData&)
            { return true; });
    nexilis::server::RoomStorage::setCreateHandler(
            [](nexilis::server::Room& room)
            {
                room.setBroadcastHandler([](uint64_t, const std::string& message, bool)
                                         { return !message.empty(); });
            });

    auto server = protocol_manager.createProtocol<nexilis::server::nxboost::TCPServer>(settings);
    server.start();

    std::this_thread::sleep_for(std::chrono::seconds(1));

    // Alice connects without any credentials and hosts a chat room.
    nexilis::client::ClientConfig alice_data;
    alice_data.setBoostTCPAddress("127.0.0.1");
    alice_data.setMode(nexilis::server::AuthenticationMode::tls);
    alice_data.setServerPublicKeySha256(identity.publicKeySha256);

    nexilis::client::ClientAPI alice_api(alice_data);
    auto alice = protocol_manager.createProtocol<nexilis::client::nxboost::TCPClient>(alice_api);
    alice.start();

    alice.sendMessage(nexilis::client::Packet::Set::General::username(alice_api, "Alice"));
    alice.sendMessage(nexilis::client::Packet::Room::Management::create(alice_api, "chat"));

    if (!waitFor([&]()
                 { return !alice_api.getActiveRooms().empty(); }))
    {
        std::cerr << "Alice failed to create the chat room" << std::endl;
        return EXIT_FAILURE;
    }

    const uint64_t room_id = alice_api.getActiveRooms()[0].getId();
    alice.sendMessage(nexilis::client::Packet::Room::Management::join(alice_api, room_id));

    if (!waitFor([&]()
                 { return alice_api.clientInRoom(); }))
    {
        std::cerr << "Alice failed to join the chat room" << std::endl;
        return EXIT_FAILURE;
    }
    std::cout << "Alice (client id " << alice_api.getClientId()
              << ") is hosting room \"chat\" (" << room_id << ")" << std::endl;

    // Bob connects anonymously, finds the chat room and joins it.
    nexilis::client::ClientConfig bob_data;
    bob_data.setBoostTCPAddress("127.0.0.1");
    bob_data.setMode(nexilis::server::AuthenticationMode::tls);
    bob_data.setServerPublicKeySha256(identity.publicKeySha256);

    nexilis::client::ClientAPI bob_api(bob_data);
    auto bob = protocol_manager.createProtocol<nexilis::client::nxboost::TCPClient>(bob_api);
    bob.start();

    // Server-side setup: the room is not visible or joinable until the server
    // admits Bob's authenticated client ID.
    if (!waitFor([&]()
                 { return bob_api.getClientId() != 0; }) ||
        !nexilis::server::RoomStorage::getRoomById(room_id))
    {
        std::cerr << "Bob was not admitted to the chat room" << std::endl;
        return EXIT_FAILURE;
    }
    nexilis::server::RoomStorage::getRoomById(room_id)->addAdmittedUser(
            bob_api.getClientId());

    bob.sendMessage(nexilis::client::Packet::Set::General::username(bob_api, "Bob"));
    bob.sendMessage(nexilis::client::Packet::Get::Info::rooms(bob_api));

    if (!waitFor([&]()
                 { return !bob_api.getActiveRooms().empty(); }))
    {
        std::cerr << "Bob failed to discover any rooms" << std::endl;
        return EXIT_FAILURE;
    }

    bob.sendMessage(nexilis::client::Packet::Room::Management::join(bob_api, room_id));

    if (!waitFor([&]()
                 { return bob_api.clientInRoom(); }))
    {
        std::cerr << "Bob failed to join the chat room" << std::endl;
        return EXIT_FAILURE;
    }

    if (!waitFor([&]()
                 {
                     auto room = alice_api.getRoom(room_id);
                     return room && room->getClients().size() == 2; }))
    {
        std::cerr << "Alice never saw Bob join the chat room" << std::endl;
        return EXIT_FAILURE;
    }
    std::cout << "Bob (client id " << bob_api.getClientId()
              << ") joined the room, both clients are ready" << std::endl;

    // The conversation. Every broadcast is delivered to everyone in the
    // room, including the sender.
    struct Turn
    {
        nexilis::client::nxboost::TCPClient& sender;
        nexilis::client::ClientAPI& api;
        std::string text;
    };

    const std::vector<Turn> conversation = {
            {alice, alice_api, "Hi Bob! Alice here."},
            {bob, bob_api, "Hey Alice! Nice to meet you."},
            {alice, alice_api, "No password, everyone can just connect!"},
            {bob, bob_api, "AuthenticationMode::tls needs no join password."},
            {alice, alice_api, "See you around, Bob!"},
            {bob, bob_api, "See you, Alice! Bye!"}};

    for (const auto& turn : conversation)
    {
        turn.sender.sendMessage(
                nexilis::client::Packet::Room::Communicate::broadcast(turn.api, turn.text));
        std::this_thread::sleep_for(std::chrono::milliseconds(300));
    }

    // Wait until both clients have received and displayed every message.
    const auto expected = conversation.size();
    std::size_t alice_printed = 0;
    std::size_t bob_printed = 0;

    const bool delivered = waitFor([&]()
                                   {
                                       printNewMessages(alice_api, room_id, "Alice", alice_printed);
                                       printNewMessages(bob_api, room_id, "Bob", bob_printed);
                                       auto alice_room = alice_api.getRoom(room_id);
                                       auto bob_room = bob_api.getRoom(room_id);
                                       return alice_room && bob_room &&
                                              alice_room->getMessages().size() >= expected &&
                                              bob_room->getMessages().size() >= expected; },
                                   std::chrono::seconds(15));

    std::this_thread::sleep_for(std::chrono::milliseconds(500));
    printNewMessages(alice_api, room_id, "Alice", alice_printed);
    printNewMessages(bob_api, room_id, "Bob", bob_printed);

    bob.stop();
    std::cout << "Bob disconnected" << std::endl;

    alice.stop();
    std::cout << "Alice disconnected" << std::endl;

    server.stop();
    std::cout << "Server stopped" << std::endl;

    return delivered ? EXIT_SUCCESS : EXIT_FAILURE;
}
