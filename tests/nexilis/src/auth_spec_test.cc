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

#include <atomic>

#include <nexilis/auth_config.hh>
#include <nexilis/client/client_protocol.hh>
#include <nexilis/command_type.hh>
#include <nexilis/logger/function_handler.hh>
#include <nexilis/logger/log.hh>
#include <nexilis/logger/log_level.hh>
#include <nexilis/message_auth.hh>
#include <nexilis/nx_protocol.hh>
#include <nexilis/server/client_storage.hh>
#include <nexilis/server/command/command.hh>
#include <nexilis/server/message/auth_message.hh>
#include <nexilis/server/message/base_message.hh>
#include <nexilis/server/message/error_message.hh>
#include <nexilis/server/message/message.hh>
#include <nexilis/server/message/message_handler.hh>
#include <nexilis/server/server_config.hh>
#include <nexilis/server/server_protocol.hh>
#include <nexilis/server/user.hh>
#include <nexilis/util.hh>

#include <algorithm>
#include <chrono>
#include <limits>
#include <memory>
#include <string>
#include <thread>
#include <vector>

using namespace nexilis;

namespace
{

class HandshakeProbe final : public client::ClientProtocol
{
public:
    explicit HandshakeProbe(client::ClientAPI& api)
        : NxClass("HandshakeProbe"),
          ClientProtocol(&api)
    {
    }

    void startHandshake(NXProtocol::Type type)
    {
        ClientProtocol::start(type);
    }

    void sendMessage(const nx_data& message) override
    {
        sent.emplace_back(message);
    }

    void sendMessage(const nx_data& message, const std::function<void()>&) override
    {
        sendMessage(message);
    }

    std::future<void> sendMessageAsync(const nx_data& message) override
    {
        sendMessage(message);
        std::promise<void> promise;
        promise.set_value();
        return promise.get_future();
    }

    std::vector<nx_data> sent;
};

TEST(ClientHandshake, PendingBoostTcpSessionCanBeClaimedOnlyOnce)
{
    server::User user(42, "127.0.0.1");
    user.beginPendingHandshake(std::chrono::steady_clock::now());
    const auto switchToken = user.getBoostTcpSwitchToken();
    ASSERT_EQ(switchToken.size(), 32u);
    EXPECT_NE(switchToken, user.getUdpToken());

    EXPECT_FALSE(user.claimPendingBoostTcpSession("127.0.0.1", user.getUdpToken()));
    EXPECT_FALSE(user.claimPendingBoostTcpSession("127.0.0.2", switchToken));
    EXPECT_FALSE(user.hasTransport(server::User::Transport::boostTcp));
    EXPECT_TRUE(user.claimPendingBoostTcpSession("127.0.0.1", switchToken));
    EXPECT_TRUE(user.getBoostTcpSwitchToken().empty());
    EXPECT_FALSE(user.claimPendingBoostTcpSession("127.0.0.1", switchToken));
    EXPECT_TRUE(user.hasTransport(server::User::Transport::boostTcp));
    user.endStreamTransport(server::User::Transport::boostTcp);
    EXPECT_FALSE(user.claimPendingBoostTcpSession("127.0.0.1", switchToken));
}

TEST(ClientHandshake, DoesNotSendBeforeTransportIsReady)
{
    client::ClientConfig config;
    config.setMode(AuthenticationMode::password_protected);
    config.setPassword("secret");
    client::ClientAPI api(config);
    HandshakeProbe protocol(api);

    protocol.startHandshake(NXProtocol::Type::BOOST_TCP_CLIENT);
    EXPECT_TRUE(protocol.sent.empty());

    protocol.updateProtocolStatus(client::ProtocolStatus::connecting);
    protocol.startHandshake(NXProtocol::Type::BOOST_TCP_CLIENT);
    EXPECT_TRUE(protocol.sent.empty());

    protocol.updateProtocolStatus(client::ProtocolStatus::error);
    protocol.startHandshake(NXProtocol::Type::AF_INET_TCP_CLIENT);
    EXPECT_TRUE(protocol.sent.empty());

    protocol.updateProtocolStatus(client::ProtocolStatus::undefined);
    protocol.startHandshake(NXProtocol::Type::BOOST_TCP_SERVER);
    EXPECT_TRUE(protocol.sent.empty());
}

TEST(ClientHandshake, SendsAccountCredentialsInInitialBoostTcpFrame)
{
    client::ClientConfig config;
    config.setMode(AuthenticationMode::password_protected);
    config.setPassword("secret");
    config.setAccountCredentials("alice", "alice-token");
    client::ClientAPI api(config);
    HandshakeProbe protocol(api);
    protocol.updateProtocolStatus(client::ProtocolStatus::connected);
    protocol.startHandshake(NXProtocol::Type::BOOST_TCP_CLIENT);

    ASSERT_EQ(protocol.sent.size(), 1u);
    const auto& frame = protocol.sent.front();
    ASSERT_EQ(frame.size(), 23u + 6 + 5 + 11);
    EXPECT_TRUE(std::all_of(frame.begin(), frame.begin() + 8,
                            [](uint8_t byte)
                            { return byte == 0; }));
    EXPECT_EQ(std::string(frame.begin() + 8, frame.begin() + 12), "NXAC");
    EXPECT_EQ(std::string(frame.begin() + 23, frame.end()), "secretalicealice-token");
}

TEST(ClientHandshake, PasswordOnlyProtectedClientSendsNoHandshake)
{
    client::ClientConfig config;
    config.setMode(AuthenticationMode::password_protected);
    config.setPassword("secret");
    client::ClientAPI api(config);
    HandshakeProbe protocol(api);
    protocol.updateProtocolStatus(client::ProtocolStatus::connected);
    protocol.startHandshake(NXProtocol::Type::BOOST_TCP_CLIENT);
    EXPECT_TRUE(protocol.sent.empty());
    EXPECT_EQ(protocol.getProtocolStatus(), client::ProtocolStatus::error);
}

TEST(ConstantTimeEquals, MatchesIdenticalStrings)
{
    EXPECT_TRUE(Util::constantTimeEquals("secret", "secret"));
    EXPECT_TRUE(Util::constantTimeEquals("", ""));
}

TEST(ConstantTimeEquals, RejectsSameLengthMismatch)
{
    EXPECT_FALSE(Util::constantTimeEquals("secret", "secrex"));
}

TEST(ConstantTimeEquals, RejectsShorterString)
{
    EXPECT_FALSE(Util::constantTimeEquals("secret", "sec"));
}

TEST(ConstantTimeEquals, RejectsLongerString)
{
    EXPECT_FALSE(Util::constantTimeEquals("secret", "secretpassword"));
}

TEST(ConstantTimeEquals, RejectsLengthMismatchEvenWhenPrefixMatches)
{
    EXPECT_FALSE(Util::constantTimeEquals("secret", "secretX"));
    EXPECT_FALSE(Util::constantTimeEquals("secretX", "secret"));
}

TEST(ConstantTimeEquals, RejectsEmptyVsNonEmpty)
{
    EXPECT_FALSE(Util::constantTimeEquals("", "a"));
    EXPECT_FALSE(Util::constantTimeEquals("a", ""));
}

TEST(AuthConfig, IsPasswordMatches)
{
    AuthConfig config(AuthenticationMode::password_protected, "secret");
    EXPECT_TRUE(config.isPassword("secret"));
    EXPECT_FALSE(config.isPassword("sec"));
    EXPECT_FALSE(config.isPassword("secretpassword"));
    EXPECT_FALSE(config.isPassword("secrex"));
}

TEST(AuthConfig, LockedModeCannotBeChanged)
{
    AuthConfig config(AuthenticationMode::default_mode, "");
    config.lockMode();
    EXPECT_TRUE(config.isModeLocked());

    config.setMode(AuthenticationMode::password_protected);
    EXPECT_EQ(config.getMode(), AuthenticationMode::default_mode);
}

TEST(ServerAuthMode, DefaultModeDoesNotWarnAndLiveConfigIsLocked)
{
    Log::stopLogging();
    std::vector<std::string> warnings;
    Log::setMinimumLevel(logger::LogLevel::Warning);
    Log::addHandler(std::make_unique<logger::FunctionHandler>(
            [&](logger::LogLevel level, const std::string& message)
            {
                if (level == logger::LogLevel::Warning)
                    warnings.push_back(message);
            }));

    server::ServerConfig config{AuthenticationMode::default_mode, ""};
    server::ServerProtocol protocol(config);
    EXPECT_TRUE(protocol.getSettings().isModeLocked());
    EXPECT_EQ(protocol.getSettings().getMode(), AuthenticationMode::default_mode);

    protocol.getSettings().setMode(AuthenticationMode::password_protected);
    EXPECT_EQ(protocol.getSettings().getMode(), AuthenticationMode::default_mode);
    Log::stopLogging();

    const auto hasWarning = [&](const std::string& text)
    {
        return std::any_of(warnings.begin(), warnings.end(),
                           [&](const std::string& message)
                           { return message.find(text) != std::string::npos; });
    };
    EXPECT_FALSE(hasWarning("default_mode"));
    EXPECT_TRUE(hasWarning("locked"));
}

TEST(ServerAuthMode, EmptyModeRejectsNewClients)
{
    server::ServerConfig config;
    server::MessageHandler handler;
    nx_data handshake(16, 0);
    handshake.insert(handshake.end(), {static_cast<uint8_t>(CommandType::getting), 0, 0});
    const auto result = handler.readMessage("address", handshake, &config);
    ASSERT_NE(result, nullptr);
    EXPECT_EQ(result->getType(), server::BaseMessage::Type::error_message);
    EXPECT_TRUE(server::ClientStorage::getAllClients().empty());
}

TEST(ServerConfig, IsPassphraseMatches)
{
    server::ServerConfig config;
    config.setPassphrase("secret");
    EXPECT_TRUE(config.isPassphrase("secret"));
    EXPECT_FALSE(config.isPassphrase("sec"));
    EXPECT_FALSE(config.isPassphrase("secretpassword"));
    EXPECT_FALSE(config.isPassphrase("secrex"));
}

TEST(ServerConfig, IsRootPasswordMatches)
{
    server::ServerConfig config;
    config.setRootPassword("rootsecret");
    EXPECT_TRUE(config.isRootPassword("rootsecret"));
    EXPECT_FALSE(config.isRootPassword("rootsec"));
    EXPECT_FALSE(config.isRootPassword("rootsecretpassword"));
    EXPECT_FALSE(config.isRootPassword("rootsecr"));
}

TEST(ServerConfig, CommandRateDefaultsAndConfigures)
{
    server::ServerConfig config;
    EXPECT_FLOAT_EQ(config.getMaxCommandRate(), NEXILIS_DEFAULT_MAX_COMMAND_RATE);

    config.setMaxCommandRate(12.0f);
    EXPECT_FLOAT_EQ(config.getMaxCommandRate(), 12.0f);

    config.setMaxCommandRate(0.5f);
    EXPECT_FLOAT_EQ(config.getMaxCommandRate(), NEXILIS_MIN_MAX_COMMAND_RATE);

    config.setMaxCommandRate(0.0f);
    EXPECT_FLOAT_EQ(config.getMaxCommandRate(), NEXILIS_MIN_MAX_COMMAND_RATE);

    config.setMaxCommandRate(-1.0f);
    EXPECT_FLOAT_EQ(config.getMaxCommandRate(), NEXILIS_MIN_MAX_COMMAND_RATE);

    config.setMaxCommandRate(std::numeric_limits<float>::quiet_NaN());
    EXPECT_FLOAT_EQ(config.getMaxCommandRate(), NEXILIS_MIN_MAX_COMMAND_RATE);

    config.setMaxCommandRate(std::numeric_limits<float>::infinity());
    EXPECT_FLOAT_EQ(config.getMaxCommandRate(), NEXILIS_MIN_MAX_COMMAND_RATE);
}

TEST(UserCommandRateLimit, ConsumesBurstRefillsAndEnforcesMinimumRate)
{
    server::User user(1, "address");
    const auto start = std::chrono::steady_clock::now();

    EXPECT_TRUE(user.acceptCommand(start, 2.0f, 2.0f));
    EXPECT_TRUE(user.acceptCommand(start, 2.0f, 2.0f));
    EXPECT_FALSE(user.acceptCommand(start, 2.0f, 2.0f));

    const auto halfSecond = start + std::chrono::milliseconds(500);
    EXPECT_TRUE(user.acceptCommand(halfSecond, 2.0f, 2.0f));
    EXPECT_FALSE(user.acceptCommand(halfSecond, 2.0f, 2.0f));

    const auto later = halfSecond + std::chrono::seconds(10);
    EXPECT_TRUE(user.acceptCommand(later, 2.0f, 2.0f));
    EXPECT_TRUE(user.acceptCommand(later, 2.0f, 2.0f));
    EXPECT_FALSE(user.acceptCommand(later, 2.0f, 2.0f));

    server::User minimumRateUser(2, "address");
    EXPECT_TRUE(minimumRateUser.acceptCommand(start, 0.0f, 0.0f));
    EXPECT_FALSE(minimumRateUser.acceptCommand(start, -1.0f, -1.0f));
    EXPECT_TRUE(minimumRateUser.acceptCommand(start + std::chrono::seconds(1),
                                              -1.0f, -1.0f));
}

TEST(MessageAuthentication, RejectsTamperingAndReplaysBeforeDispatch)
{
    server::ClientStorage::clear();
    struct ClearClients
    {
        ~ClearClients()
        {
            server::ClientStorage::clear();
        }
    } cleanup;
    auto user = std::make_unique<server::User>(42, "127.0.0.1");
    const auto key = user->getUdpToken();
    server::ClientStorage::add(std::move(user));

    server::ServerConfig config;
    config.setMode(AuthenticationMode::default_mode);
    server::MessageHandler handler;
    auto request = [](uint64_t id)
    {
        auto bytes = Util::convertToByteVector(uint64_t{42});
        auto messageId = Util::convertToByteVector(id);
        bytes.insert(bytes.end(), messageId.begin(), messageId.end());
        bytes.push_back(static_cast<uint8_t>(CommandType::getting));
        bytes.push_back(0);
        return bytes;
    };

    auto first = request(1);
    auto signedFirst = message_auth::sign(first, key);
    ASSERT_FALSE(signedFirst.empty());
    ASSERT_EQ(signedFirst.size(), first.size() + message_auth::tag_size);
    EXPECT_TRUE(std::equal(first.begin(), first.begin() + message_auth::request_header_size,
                           signedFirst.begin()));
    EXPECT_TRUE(std::equal(first.begin() + message_auth::request_header_size, first.end(),
                           signedFirst.begin() + message_auth::request_header_size +
                                   message_auth::tag_size));
    EXPECT_EQ(handler.readMessage("127.0.0.1", first, &config), nullptr);
    EXPECT_EQ(handler.readMessage("127.0.0.1", message_auth::sign(first, std::string(32, '0')), &config), nullptr);
    auto tamperedTag = signedFirst;
    tamperedTag[message_auth::request_header_size] ^= 1;
    EXPECT_EQ(handler.readMessage("127.0.0.1", tamperedTag, &config), nullptr);
    auto tamperedCommand = signedFirst;
    tamperedCommand[message_auth::request_header_size + message_auth::tag_size] ^= 1;
    EXPECT_EQ(handler.readMessage("127.0.0.1", tamperedCommand, &config), nullptr);

    ASSERT_NE(handler.readMessage("127.0.0.1", signedFirst, &config), nullptr);
    EXPECT_EQ(handler.readMessage("127.0.0.1", signedFirst, &config), nullptr);
    ASSERT_NE(handler.readMessage("127.0.0.1", message_auth::sign(request(3), key), &config), nullptr);
    ASSERT_NE(handler.readMessage("127.0.0.1", message_auth::sign(request(2), key), &config), nullptr);
    EXPECT_EQ(handler.readMessage("127.0.0.1", message_auth::sign(request(2), key), &config), nullptr);
    ASSERT_NE(handler.readMessage("127.0.0.1", message_auth::sign(request(2000), key), &config), nullptr);
    EXPECT_EQ(handler.readMessage("127.0.0.1", signedFirst, &config), nullptr);
}

TEST(MessageAuthentication, KeepsVariableLengthCommandAtEnd)
{
    const std::string key(32, 'a');
    nx_data request(16, 0);
    request.insert(request.end(), {static_cast<uint8_t>(CommandType::setting), 0, 'a', 'b', 'c'});

    const auto signedRequest = message_auth::sign(request, key);
    ASSERT_EQ(signedRequest.size(), request.size() + message_auth::tag_size);
    EXPECT_EQ(nx_data(signedRequest.end() - 5, signedRequest.end()),
              nx_data({static_cast<uint8_t>(CommandType::setting), 0, 'a', 'b', 'c'}));

    nx_data verified;
    EXPECT_TRUE(message_auth::verify(signedRequest, key, verified));
    EXPECT_EQ(verified, request);
}

class AuthTestProtocol : public NXProtocol
{
public:
    explicit AuthTestProtocol(Type type)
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

nx_data authCommand(uint8_t action, const std::string& password)
{
    nx_data command{static_cast<uint8_t>(CommandType::authentication), action};
    command.insert(command.end(), password.begin(), password.end());
    return command;
}

server::ServerConfig rootAuthSettings()
{
    server::ServerConfig config;
    config.setMode(AuthenticationMode::password_protected);
    config.setPassphrase("session-secret");
    config.setRootPassword("root-secret");
    return config;
}

TEST(AuthCommand, PassphraseCommandCannotGrantCommonAccess)
{
    server::Command command(rootAuthSettings());
    server::User user(1, "test-address");
    AuthTestProtocol protocol(NXProtocol::Type::BOOST_TCP_SERVER);

    EXPECT_EQ(command.read(authCommand(2, "session-secret"), user, protocol, 1),
              server::CommandResult::unauthorized);
    EXPECT_FALSE(user.hasCommonAccess());
}

TEST(AuthCommand, RootCommandRequiresAuthenticatedTlsTcpSession)
{
    auto config = rootAuthSettings();
    server::Command command(config);
    server::User user(1, "test-address");
    AuthTestProtocol tcp(NXProtocol::Type::BOOST_TCP_SERVER);
    AuthTestProtocol udp(NXProtocol::Type::BOOST_UDP_SERVER);
    const auto correct = authCommand(1, "root-secret");

    EXPECT_EQ(command.read(correct, user, tcp, 1), server::CommandResult::unauthorized);
    user.setCommonAccess(true);
    EXPECT_EQ(command.read(correct, user, udp, 2), server::CommandResult::unauthorized);

    config.setTls(false);
    server::Command plaintext(config);
    EXPECT_EQ(plaintext.read(correct, user, tcp, 3), server::CommandResult::unauthorized);

    config.setTls(true);
    config.setMode(AuthenticationMode::default_mode);
    server::Command open(config);
    EXPECT_EQ(open.read(correct, user, tcp, 4), server::CommandResult::unauthorized);
    EXPECT_FALSE(user.hasRootAccess());
}

TEST(AuthCommand, RootCommandAllowsAuthenticatedClient)
{
    server::Command command(rootAuthSettings());
    server::User user(1, "test-address");
    user.setCommonAccess(true);
    AuthTestProtocol tcp(NXProtocol::Type::BOOST_TCP_SERVER);

    EXPECT_EQ(command.read(authCommand(1, "wrong"), user, tcp, 1), server::CommandResult::unauthorized);
    EXPECT_EQ(command.read(authCommand(1, "root-secret"), user, tcp, 2), server::CommandResult::success);
    EXPECT_TRUE(user.hasRootAccess());
}

TEST(AuthCommand, RootCommandRejectsUnsetRootPassword)
{
    auto config = rootAuthSettings();
    config.setRootPassword("");
    server::Command command(config);
    server::User user(1, "test-address");
    user.setCommonAccess(true);
    AuthTestProtocol tcp(NXProtocol::Type::BOOST_TCP_SERVER);

    EXPECT_EQ(command.read(authCommand(1, ""), user, tcp, 1), server::CommandResult::unauthorized);
    EXPECT_FALSE(user.hasRootAccess());
}

TEST(AuthCommand, RootFailuresLockOutAddressAcrossSessions)
{
    server::Command command(rootAuthSettings());
    server::User user(1, "test-address");
    user.setCommonAccess(true);
    AuthTestProtocol tcp(NXProtocol::Type::BOOST_TCP_SERVER);

    for (uint64_t messageId = 1; messageId <= 5; ++messageId)
    {
        EXPECT_EQ(command.read(authCommand(1, "wrong"), user, tcp, messageId),
                  server::CommandResult::unauthorized);
    }
    EXPECT_EQ(command.read(authCommand(1, "root-secret"), user, tcp, 6),
              server::CommandResult::unauthorized);
    EXPECT_FALSE(user.hasRootAccess());

    server::User reconnected(2, "test-address");
    reconnected.setCommonAccess(true);
    EXPECT_EQ(command.read(authCommand(1, "root-secret"), reconnected, tcp, 7),
              server::CommandResult::unauthorized);
    EXPECT_FALSE(reconnected.hasRootAccess());

    server::User otherAddress(3, "other-address");
    otherAddress.setCommonAccess(true);
    EXPECT_EQ(command.read(authCommand(1, "root-secret"), otherAddress, tcp, 8),
              server::CommandResult::success);
    EXPECT_TRUE(otherAddress.hasRootAccess());
}

TEST(AuthCommand, RootFailureTableSaturationDoesNotBlockNewAdministrator)
{
    server::Command command(rootAuthSettings());
    AuthTestProtocol tcp(NXProtocol::Type::BOOST_TCP_SERVER);
    const auto wrong = authCommand(1, "wrong");
    const auto correct = authCommand(1, "root-secret");
    server::User locked(1, "locked-address");
    locked.setCommonAccess(true);

    for (uint64_t messageId = 1; messageId <= 5; ++messageId)
    {
        EXPECT_EQ(command.read(wrong, locked, tcp, messageId),
                  server::CommandResult::unauthorized);
    }
    for (uint64_t index = 0; index < 4095; ++index)
    {
        server::User user(index + 2, "failed-address-" + std::to_string(index));
        user.setCommonAccess(true);
        ASSERT_EQ(command.read(wrong, user, tcp, index + 6),
                  server::CommandResult::unauthorized);
    }

    server::User administrator(5000, "new-admin-address");
    administrator.setCommonAccess(true);
    EXPECT_EQ(command.read(correct, administrator, tcp, 5001),
              server::CommandResult::success);
    EXPECT_TRUE(administrator.hasRootAccess());

    server::User attacker(5001, "new-failed-address");
    attacker.setCommonAccess(true);
    EXPECT_EQ(command.read(wrong, attacker, tcp, 5002),
              server::CommandResult::unauthorized);
    EXPECT_EQ(command.read(correct, locked, tcp, 5003),
              server::CommandResult::unauthorized);
    EXPECT_FALSE(locked.hasRootAccess());
}

class MessageHandlerPasswordProtectedTest : public ::testing::Test
{
protected:
    server::ServerConfig config{AuthenticationMode::password_protected, "secret"};
    server::MessageHandler handler;

    void SetUp() override
    {
        config.setAccountAuthenticator([](std::string_view account, std::string_view credential)
                                       { return !account.empty() && credential == std::string(account) + "-secret"; });
    }

    void TearDown() override
    {
        server::ClientStorage::clear();
    }

    std::unique_ptr<server::BaseMessage> sendPassword(const std::string& password)
    {
        return handler.readMessage("test_address", Util::convertToByteVector(password), &config);
    }

    nx_data accountPayload(
            const std::string& password, const std::string& account,
            const std::string& credential, uint64_t handshakeId = 0)
    {
        static std::atomic<uint64_t> nextHandshakeId{1};
        const auto id = handshakeId == 0 ? nextHandshakeId.fetch_add(1) : handshakeId;
        nx_data payload(8, 0);
        payload.insert(payload.end(), {'N', 'X', 'A', 'C'});
        const auto idBytes = Util::convertToByteVector(id);
        payload.insert(payload.end(), idBytes.begin(), idBytes.end());
        payload.emplace_back(static_cast<uint8_t>(password.size()));
        payload.emplace_back(static_cast<uint8_t>(account.size()));
        payload.emplace_back(static_cast<uint8_t>(credential.size()));
        payload.insert(payload.end(), password.begin(), password.end());
        payload.insert(payload.end(), account.begin(), account.end());
        payload.insert(payload.end(), credential.begin(), credential.end());
        return payload;
    }

    std::unique_ptr<server::BaseMessage> sendAccount(
            const std::string& password, const std::string& account,
            const std::string& credential)
    {
        return handler.readMessage("test_address", accountPayload(password, account, credential), &config);
    }
};

TEST_F(MessageHandlerPasswordProtectedTest, AccountModeRejectsLegacyAndInvalidCredentials)
{
    config.setAccountAuthenticator([](std::string_view account, std::string_view credential)
                                   { return account == "alice" && credential == "alice-secret"; });
    EXPECT_EQ(sendPassword("secret")->getType(), server::BaseMessage::Type::error_message);
    EXPECT_EQ(sendAccount("secret", "alice", "wrong")->getType(),
              server::BaseMessage::Type::error_message);
    EXPECT_EQ(sendAccount("wrong", "alice", "alice-secret")->getType(),
              server::BaseMessage::Type::error_message);
    EXPECT_TRUE(server::ClientStorage::getAllClients().empty());
}

TEST_F(MessageHandlerPasswordProtectedTest, AccountModeBindsIdentityAndLimitsSessions)
{
    config.setAccountAuthenticator([](std::string_view account, std::string_view credential)
                                   { return account == "alice" && credential == "alice-secret"; });
    auto first = sendAccount("secret", "alice", "alice-secret");
    ASSERT_NE(first, nullptr);
    EXPECT_EQ(first->getType(), server::BaseMessage::Type::auth_message);
    auto users = server::ClientStorage::getAllClients();
    ASSERT_EQ(users.size(), 1u);
    EXPECT_EQ(users.front()->getAccountId(), "alice");

    EXPECT_EQ(sendAccount("secret", "alice", "alice-secret")->getType(),
              server::BaseMessage::Type::error_message);
    ASSERT_TRUE(server::ClientStorage::remove(users.front()->getId()));
    auto next = sendAccount("secret", "alice", "alice-secret");
    ASSERT_NE(next, nullptr);
    EXPECT_EQ(next->getType(), server::BaseMessage::Type::auth_message);
}

TEST_F(MessageHandlerPasswordProtectedTest, RejectsReplayedAccountHandshake)
{
    int authCalls = 0;
    config.setAccountAuthenticator([&](std::string_view account, std::string_view credential)
                                   {
                                       ++authCalls;
                                       return !account.empty() && credential == std::string(account) + "-secret"; });

    const auto frame = accountPayload("secret", "alice", "alice-secret", 4242);
    auto first = handler.readMessage("replay-address", frame, &config);
    ASSERT_NE(first, nullptr);
    EXPECT_EQ(first->getType(), server::BaseMessage::Type::auth_message);
    EXPECT_EQ(authCalls, 1);

    EXPECT_EQ(handler.readMessage("replay-address", frame, &config), nullptr);
    EXPECT_EQ(authCalls, 1);
    ASSERT_EQ(server::ClientStorage::getClientsByIpAddress("replay-address").size(), 1u);

    // A fresh nonce for the same account is still accepted once the old
    // session is gone.
    ASSERT_TRUE(server::ClientStorage::remove(
            server::ClientStorage::getClientsByIpAddress("replay-address").front()->getId()));
    auto second = handler.readMessage(
            "replay-address", accountPayload("secret", "alice", "alice-secret", 4243), &config);
    ASSERT_NE(second, nullptr);
    EXPECT_EQ(second->getType(), server::BaseMessage::Type::auth_message);
}

TEST_F(MessageHandlerPasswordProtectedTest, AccountModeAlsoLimitsSessionsPerAddress)
{
    config.setAccountAuthenticator([](std::string_view account, std::string_view credential)
                                   { return account == "alice" && credential == "alice-secret"; });
    config.setMaxSessionsPerAccount(4);
    config.setMaxSessionsPerAddress(2);
    EXPECT_EQ(sendAccount("secret", "alice", "alice-secret")->getType(),
              server::BaseMessage::Type::auth_message);
    EXPECT_EQ(sendAccount("secret", "alice", "alice-secret")->getType(),
              server::BaseMessage::Type::auth_message);
    EXPECT_EQ(sendAccount("secret", "alice", "alice-secret")->getType(),
              server::BaseMessage::Type::error_message);
    EXPECT_EQ(server::ClientStorage::getAllClients().size(), 2u);
}

TEST_F(MessageHandlerPasswordProtectedTest, DistributedAccountsCannotConsumeReservedSlots)
{
    config.setMaxClients(4);
    config.setMaxSessionsPerAddress(1);
    config.setReservedClientSlots(1);
    config.setPriorityAccountPredicate([](std::string_view account)
                                       { return account == "moderator"; });
    auto connect = [&](const std::string& account)
    {
        return handler.readMessage(account, accountPayload("secret", account, account + "-secret"), &config);
    };

    for (const auto* account : {"alice", "bob", "charlie"})
        ASSERT_EQ(connect(account)->getType(), server::BaseMessage::Type::auth_message);
    EXPECT_EQ(connect("dave")->getType(), server::BaseMessage::Type::error_message);
    EXPECT_EQ(server::ClientStorage::getAllClients().size(), 3u);

    ASSERT_EQ(connect("moderator")->getType(), server::BaseMessage::Type::auth_message);
    EXPECT_EQ(server::ClientStorage::getAllClients().size(), 4u);
    EXPECT_EQ(connect("erin")->getType(), server::BaseMessage::Type::error_message);

    const auto alice = server::ClientStorage::getClientsByIpAddress("alice");
    ASSERT_EQ(alice.size(), 1u);
    ASSERT_TRUE(server::ClientStorage::remove(alice.front()->getId()));
    EXPECT_EQ(connect("dave")->getType(), server::BaseMessage::Type::auth_message);
}

TEST_F(MessageHandlerPasswordProtectedTest, PasswordOnlyAndMissingAuthenticatorRejectAdmission)
{
    auto result = sendPassword("secret");
    ASSERT_NE(result, nullptr);
    EXPECT_EQ(result->getType(), server::BaseMessage::Type::error_message);
    config.setAccountAuthenticator({});
    result = sendAccount("secret", "alice", "alice-secret");
    ASSERT_NE(result, nullptr);
    EXPECT_EQ(result->getType(), server::BaseMessage::Type::error_message);
    EXPECT_TRUE(server::ClientStorage::getAllClients().empty());
}

TEST_F(MessageHandlerPasswordProtectedTest, RejectedPasswordsDoNotPublishUsers)
{
    for (int attempt = 0; attempt < 10; ++attempt)
        EXPECT_EQ(sendPassword("wrong")->getType(), server::BaseMessage::Type::error_message);
    EXPECT_TRUE(server::ClientStorage::getAllClients().empty());
}

TEST_F(MessageHandlerPasswordProtectedTest, WrongShortPasswordReturnsAuthError)
{
    auto result = sendPassword("abc");
    ASSERT_NE(result, nullptr);
    EXPECT_EQ(result->getType(), server::BaseMessage::Type::error_message);
}

TEST_F(MessageHandlerPasswordProtectedTest, WrongLongPasswordReturnsAuthError)
{
    auto result = sendPassword("a-much-longer-wrong-password");
    ASSERT_NE(result, nullptr);
    EXPECT_EQ(result->getType(), server::BaseMessage::Type::error_message);
}

TEST_F(MessageHandlerPasswordProtectedTest, CorrectLengthWrongPasswordReturnsAuthError)
{
    auto result = sendPassword("secrer");
    ASSERT_NE(result, nullptr);
    EXPECT_EQ(result->getType(), server::BaseMessage::Type::error_message);
}

TEST_F(MessageHandlerPasswordProtectedTest, EmptyPasswordReturnsAuthError)
{
    auto result = sendPassword("");
    ASSERT_NE(result, nullptr);
    EXPECT_EQ(result->getType(), server::BaseMessage::Type::error_message);
}

TEST_F(MessageHandlerPasswordProtectedTest, RepeatedFailuresLockOutAddress)
{
    for (int i = 0; i < 5; ++i)
    {
        auto result = sendPassword("wrong");
        ASSERT_NE(result, nullptr);
        EXPECT_EQ(result->getType(), server::BaseMessage::Type::error_message);
    }

    // The correct passphrase is rejected while the source address is locked out.
    auto blocked = sendAccount("secret", "alice", "alice-secret");
    ASSERT_NE(blocked, nullptr);
    EXPECT_EQ(blocked->getType(), server::BaseMessage::Type::error_message);

    // A different source address is unaffected by the lockout.
    auto other = handler.readMessage("other_address", accountPayload("secret", "alice", "alice-secret"), &config);
    ASSERT_NE(other, nullptr);
    EXPECT_EQ(other->getType(), server::BaseMessage::Type::auth_message);
}

TEST_F(MessageHandlerPasswordProtectedTest, FullFailureTableAdmitsNewValidAddress)
{
    const auto wrong = Util::convertToByteVector("wrong");
    const auto correct = accountPayload("secret", "alice", "alice-secret");
    for (unsigned attempt = 0; attempt < 5; ++attempt)
        ASSERT_EQ(handler.readMessage("locked-address", wrong, &config)->getType(),
                  server::BaseMessage::Type::error_message);
    for (unsigned index = 0; index < 4095; ++index)
        ASSERT_EQ(handler.readMessage("failed-" + std::to_string(index), wrong, &config)->getType(),
                  server::BaseMessage::Type::error_message);

    // The table is full, but an address with no failures can still authenticate.
    auto admitted = handler.readMessage("fresh-valid", correct, &config);
    ASSERT_NE(admitted, nullptr);
    EXPECT_EQ(admitted->getType(), server::BaseMessage::Type::auth_message);

    // A new failure gets a bounded record, and the existing lockout survives
    // eviction while non-blocked records remain available.
    for (unsigned attempt = 0; attempt < 5; ++attempt)
        ASSERT_EQ(handler.readMessage("fresh-invalid", wrong, &config)->getType(),
                  server::BaseMessage::Type::error_message);
    EXPECT_EQ(handler.readMessage("fresh-invalid", correct, &config)->getType(),
              server::BaseMessage::Type::error_message);
    EXPECT_EQ(handler.readMessage("locked-address", correct, &config)->getType(),
              server::BaseMessage::Type::error_message);

    auto account = sendAccount("secret", "bob", "bob-secret");
    ASSERT_NE(account, nullptr);
    EXPECT_EQ(account->getType(), server::BaseMessage::Type::auth_message);
}

TEST_F(MessageHandlerPasswordProtectedTest, SuccessfulAuthClearsFailureState)
{
    for (int i = 0; i < 4; ++i)
    {
        auto result = sendPassword("wrong");
        ASSERT_NE(result, nullptr);
        EXPECT_EQ(result->getType(), server::BaseMessage::Type::error_message);
    }

    auto result = sendAccount("secret", "alice", "alice-secret");
    ASSERT_NE(result, nullptr);
    EXPECT_EQ(result->getType(), server::BaseMessage::Type::auth_message);

    // Another user from the same address starts with a fresh counter.
    for (int i = 0; i < 4; ++i)
    {
        auto retry = handler.readMessage("test_address", Util::convertToByteVector("wrong"), &config);
        ASSERT_NE(retry, nullptr);
        EXPECT_EQ(retry->getType(), server::BaseMessage::Type::error_message);
    }
    auto stillAllowed = sendAccount("secret", "bob", "bob-secret");
    ASSERT_NE(stillAllowed, nullptr);
    EXPECT_EQ(stillAllowed->getType(), server::BaseMessage::Type::auth_message);
}

class MessageHandlerDefaultTest : public ::testing::Test
{
protected:
    server::ServerConfig config{AuthenticationMode::default_mode, ""};
    server::MessageHandler handler;

    void TearDown() override
    {
        server::ClientStorage::clear();
    }

    // Build a framed command payload exactly as the default-mode client sends it:
    // 8 byte client id (0 for a brand new client) + 8 byte message id +
    // the "getting" / "client_id" command bytes.
    std::unique_ptr<server::BaseMessage> sendHandshake(const std::string& address = "test_address")
    {
        static std::atomic<uint64_t> nextMessageId{100};
        nx_data payload;
        auto clientIdBytes = Util::convertToByteVector(static_cast<uint64_t>(0));
        auto messageIdBytes = Util::convertToByteVector(nextMessageId.fetch_add(1));
        payload.insert(payload.end(), clientIdBytes.begin(), clientIdBytes.end());
        payload.insert(payload.end(), messageIdBytes.begin(), messageIdBytes.end());
        payload.emplace_back(static_cast<uint8_t>(CommandType::getting));
        payload.emplace_back(0);
        payload.emplace_back(0);
        return handler.readMessage(address, payload, &config);
    }
};

TEST_F(MessageHandlerDefaultTest, NewClientReceivesAuthMessageWithId)
{
    auto result = sendHandshake();
    ASSERT_NE(result, nullptr);
    EXPECT_EQ(result->getType(), server::BaseMessage::Type::auth_message);

    // The user must now be registered so its client id stays stable.
    auto stored = server::ClientStorage::getClientsByIpAddress("test_address");
    ASSERT_FALSE(stored.empty());
    EXPECT_NE(stored[0]->getId(), 0);
}

TEST_F(MessageHandlerDefaultTest, RegistrationIsLimitedPerAddress)
{
    config.setMaxSessionsPerAddress(20);
    for (unsigned attempt = 0; attempt < 20; ++attempt)
        ASSERT_NE(sendHandshake(), nullptr);
    EXPECT_EQ(sendHandshake(), nullptr);
    EXPECT_EQ(server::ClientStorage::getAllClients().size(), 20);
}

TEST_F(MessageHandlerDefaultTest, RejectsReplayedHandshakeButAcceptsAnotherClientAtSameAddress)
{
    auto handshake = [](uint64_t messageId)
    {
        nx_data payload = Util::convertToByteVector(static_cast<uint64_t>(0));
        auto idBytes = Util::convertToByteVector(messageId);
        payload.insert(payload.end(), idBytes.begin(), idBytes.end());
        payload.emplace_back(static_cast<uint8_t>(CommandType::getting));
        payload.emplace_back(0);
        payload.emplace_back(0);
        return payload;
    };

    const auto first = handshake(1);
    EXPECT_NE(handler.readMessage("shared-address", first, &config), nullptr);
    EXPECT_EQ(handler.readMessage("shared-address", first, &config), nullptr);
    EXPECT_NE(handler.readMessage("shared-address", handshake(2), &config), nullptr);
    EXPECT_EQ(server::ClientStorage::getClientsByIpAddress("shared-address").size(), 2u);
}

TEST_F(MessageHandlerDefaultTest, LiveSessionsAreLimitedPerAddressAndRecoverAfterRemoval)
{
    EXPECT_EQ(config.getMaxSessionsPerAddress(), 8u);
    for (unsigned attempt = 0; attempt < 8; ++attempt)
        ASSERT_NE(sendHandshake(), nullptr);
    EXPECT_EQ(sendHandshake(), nullptr);
    EXPECT_EQ(server::ClientStorage::getAllClients().size(), 8u);

    const auto users = server::ClientStorage::getClientsByIpAddress("test_address");
    ASSERT_EQ(users.size(), 8u);
    ASSERT_TRUE(server::ClientStorage::remove(users.front()->getId()));
    EXPECT_NE(sendHandshake(), nullptr);
    EXPECT_EQ(server::ClientStorage::getAllClients().size(), 8u);
}

TEST_F(MessageHandlerDefaultTest, ConfiguredTotalClientLimitAppliesAcrossAddresses)
{
    config.setMaxClients(2);
    config.setMaxSessionsPerAddress(1);
    EXPECT_NE(sendHandshake("address-a"), nullptr);
    EXPECT_EQ(sendHandshake("address-a"), nullptr);
    EXPECT_NE(sendHandshake("address-b"), nullptr);
    EXPECT_EQ(sendHandshake("address-c"), nullptr);
    EXPECT_EQ(server::ClientStorage::getAllClients().size(), 2u);

    const auto users = server::ClientStorage::getClientsByIpAddress("address-a");
    ASSERT_EQ(users.size(), 1u);
    ASSERT_TRUE(server::ClientStorage::remove(users.front()->getId()));
    EXPECT_NE(sendHandshake("address-c"), nullptr);
    EXPECT_EQ(server::ClientStorage::getAllClients().size(), 2u);
}

TEST_F(MessageHandlerDefaultTest, ReservedSlotsRejectDistributedDefaultClients)
{
    config.setMaxClients(3);
    config.setMaxSessionsPerAddress(1);
    config.setReservedClientSlots(1);
    EXPECT_NE(sendHandshake("address-a"), nullptr);
    EXPECT_NE(sendHandshake("address-b"), nullptr);
    EXPECT_EQ(sendHandshake("address-c"), nullptr);
    EXPECT_EQ(server::ClientStorage::getAllClients().size(), 2u);
}

TEST_F(MessageHandlerDefaultTest, RejectedAdmissionsDoNotFillRegistrationAddressTable)
{
    config.setMaxClients(0);
    for (unsigned index = 0; index < 4096; ++index)
        ASSERT_EQ(sendHandshake("rejected-" + std::to_string(index)), nullptr);

    config.setMaxClients(1);
    EXPECT_NE(sendHandshake("new-address"), nullptr);
    EXPECT_EQ(server::ClientStorage::getAllClients().size(), 1u);
}

TEST_F(MessageHandlerDefaultTest, RegistrationAddressTableEvictsOldestEntry)
{
    config.setMaxClients(1);
    for (unsigned index = 0; index < 4096; ++index)
    {
        ASSERT_NE(sendHandshake("address-" + std::to_string(index)), nullptr);
        server::ClientStorage::clear();
    }
    EXPECT_NE(sendHandshake("fresh-address"), nullptr);
    EXPECT_EQ(server::ClientStorage::getAllClients().size(), 1u);
}

TEST_F(MessageHandlerDefaultTest, InvalidHandshakeDoesNotAllocateUser)
{
    EXPECT_EQ(handler.readMessage("test_address", nx_data{1, 2, 3}, &config), nullptr);
    EXPECT_TRUE(server::ClientStorage::getAllClients().empty());
}

TEST_F(MessageHandlerDefaultTest, DropsCommandsOverThePerClientRateLimit)
{
    auto request = [](uint64_t clientId, const std::string& token, uint64_t messageId)
    {
        nx_data payload = Util::convertToByteVector(clientId);
        auto messageIdBytes = Util::convertToByteVector(messageId);
        payload.insert(payload.end(), messageIdBytes.begin(), messageIdBytes.end());
        payload.emplace_back(static_cast<uint8_t>(CommandType::getting));
        payload.emplace_back(0);
        payload.emplace_back(0);
        return message_auth::sign(payload, token);
    };

    auto first = sendHandshake();
    ASSERT_NE(first, nullptr);
    ASSERT_EQ(first->getType(), server::BaseMessage::Type::auth_message);

    auto stored = server::ClientStorage::getClientsByIpAddress("test_address");
    ASSERT_FALSE(stored.empty());
    const auto clientId = stored[0]->getId();
    const auto token = stored[0]->getUdpToken();

    config.setMaxCommandRate(NEXILIS_MIN_MAX_COMMAND_RATE);
    ASSERT_NE(handler.readMessage("test_address", request(clientId, token, 200), &config),
              nullptr);
    EXPECT_EQ(handler.readMessage("test_address", request(clientId, token, 201), &config),
              nullptr);

    // A non-positive setting is clamped instead of disabling the limiter.
    config.setMaxCommandRate(0.0f);
    EXPECT_FLOAT_EQ(config.getMaxCommandRate(), NEXILIS_MIN_MAX_COMMAND_RATE);

    auto secondHandshake = sendHandshake("second_address");
    ASSERT_NE(secondHandshake, nullptr);
    auto secondStored = server::ClientStorage::getClientsByIpAddress("second_address");
    ASSERT_FALSE(secondStored.empty());
    const auto secondId = secondStored[0]->getId();
    const auto secondToken = secondStored[0]->getUdpToken();
    ASSERT_NE(handler.readMessage("second_address",
                                  request(secondId, secondToken, 300), &config),
              nullptr);
    EXPECT_EQ(handler.readMessage("second_address",
                                  request(secondId, secondToken, 301), &config),
              nullptr);
}

TEST_F(MessageHandlerDefaultTest, SecondMessageFromSameClientIsHandledAsCommand)
{
    auto first = sendHandshake();
    ASSERT_NE(first, nullptr);
    ASSERT_EQ(first->getType(), server::BaseMessage::Type::auth_message);

    auto stored = server::ClientStorage::getClientsByIpAddress("test_address");
    ASSERT_FALSE(stored.empty());
    auto clientId = stored[0]->getId();

    // Send a "getting" / "client_id" command from the now-registered client
    // using its assigned id. This must be processed as a normal command.
    nx_data payload;
    auto clientIdBytes = Util::convertToByteVector(clientId);
    auto messageIdBytes = Util::convertToByteVector(static_cast<uint64_t>(200));
    payload.insert(payload.end(), clientIdBytes.begin(), clientIdBytes.end());
    payload.insert(payload.end(), messageIdBytes.begin(), messageIdBytes.end());
    payload.emplace_back(static_cast<uint8_t>(CommandType::getting));
    payload.emplace_back(0);
    payload.emplace_back(0);

    auto signedPayload = message_auth::sign(payload, stored[0]->getUdpToken());
    ASSERT_FALSE(signedPayload.empty());
    auto second = handler.readMessage("test_address", signedPayload, &config);
    ASSERT_NE(second, nullptr);
    EXPECT_EQ(second->getType(), server::BaseMessage::Type::message);

    // The user id must not have changed between messages.
    auto again = server::ClientStorage::getClientsByIpAddress("test_address");
    ASSERT_FALSE(again.empty());
    EXPECT_EQ(again[0]->getId(), clientId);
}

} // namespace

namespace
{
class ClientStorageSpecTest : public ::testing::Test
{
protected:
    void SetUp() override
    {
        server::ClientStorage::clear();
    }
    void TearDown() override
    {
        server::ClientStorage::clear();
    }
};

TEST_F(ClientStorageSpecTest, SnapshotsAndLookupsOwnUsersAcrossRemoval)
{
    ASSERT_TRUE(server::ClientStorage::add(std::make_unique<server::User>(1, "address")));
    auto held = server::ClientStorage::getClientById(1);
    auto snapshot = server::ClientStorage::getAllClients();
    auto diagnostic = server::ClientStorage::getClientsByIpAddress("address");
    std::weak_ptr<server::User> lifetime = held;
    ASSERT_TRUE(server::ClientStorage::remove(1));
    EXPECT_EQ(server::ClientStorage::getClientById(1), nullptr);
    server::ClientStorage::clear();
    EXPECT_EQ(held->getId(), 1);
    ASSERT_EQ(snapshot.size(), 1);
    EXPECT_EQ(snapshot[0], held);
    ASSERT_EQ(diagnostic.size(), 1);
    EXPECT_EQ(diagnostic[0], held);
    snapshot.clear();
    diagnostic.clear();
    held.reset();
    EXPECT_TRUE(lifetime.expired());
}

TEST_F(ClientStorageSpecTest, MessageRetainsUserUntilDispatchEnds)
{
    server::ServerConfig config;
    config.setMode(AuthenticationMode::default_mode);
    server::MessageHandler handler;
    nx_data handshake(8, 0);
    const auto messageId = Util::convertToByteVector(static_cast<uint64_t>(100));
    handshake.insert(handshake.end(), messageId.begin(), messageId.end());
    handshake.emplace_back(static_cast<uint8_t>(CommandType::getting));
    handshake.emplace_back(0);
    handshake.emplace_back(0);
    auto message = handler.readMessage("address", handshake, &config);
    ASSERT_NE(message, nullptr);
    ASSERT_NE(message->getUser(), nullptr);
    const auto id = message->getUser()->getId();
    std::weak_ptr<server::User> lifetime = server::ClientStorage::getClientById(id);
    ASSERT_TRUE(server::ClientStorage::remove(id));
    EXPECT_FALSE(lifetime.expired());
    EXPECT_EQ(message->getUser()->getId(), id);
    message->getUser()->setUsername("retained");
    message.reset();
    EXPECT_TRUE(lifetime.expired());
}

TEST_F(ClientStorageSpecTest, EstablishedMessageRetainsUserAcrossClear)
{
    auto user = std::make_shared<server::User>(42, "address");
    const auto token = user->getUdpToken();
    std::weak_ptr<server::User> lifetime = user;
    ASSERT_TRUE(server::ClientStorage::add(user));
    auto request = Util::convertToByteVector(uint64_t{42});
    auto messageId = Util::convertToByteVector(uint64_t{1});
    request.insert(request.end(), messageId.begin(), messageId.end());
    request.insert(request.end(), {static_cast<uint8_t>(CommandType::getting), 0});
    server::ServerConfig config;
    config.setMode(AuthenticationMode::default_mode);
    server::MessageHandler handler;
    auto message = handler.readMessage("address", message_auth::sign(request, token), &config);
    ASSERT_NE(message, nullptr);
    user.reset();
    server::ClientStorage::clear();
    EXPECT_FALSE(lifetime.expired());
    EXPECT_EQ(message->getUser()->getId(), 42);
    message.reset();
    EXPECT_TRUE(lifetime.expired());
}

TEST_F(ClientStorageSpecTest, RejectsNullAndDuplicateUsersAndIdCollisions)
{
    EXPECT_FALSE(server::ClientStorage::add(nullptr));
    ASSERT_TRUE(server::ClientStorage::add(std::make_unique<server::User>(1, "address")));
    EXPECT_FALSE(server::ClientStorage::add(std::make_unique<server::User>(1, "duplicate")));
    ASSERT_TRUE(server::ClientStorage::add(std::make_unique<server::User>(2, "other")));
    auto user = server::ClientStorage::getClientById(1);
    user->setRootAccess(true);
    EXPECT_FALSE(server::ClientStorage::updateId(*user, 2));
    EXPECT_TRUE(server::ClientStorage::updateId(*user, 3));
    EXPECT_FALSE(server::ClientStorage::contains(1));
    EXPECT_EQ(server::ClientStorage::getClientById(3), user);
}

TEST_F(ClientStorageSpecTest, ConcurrentLookupEnumerationAndRemovalKeepUsersAlive)
{
    std::vector<std::thread> workers;
    for (uint64_t worker = 0; worker < 4; ++worker)
        workers.emplace_back([worker]
                             {
            for (uint64_t index = 1; index <= 100; ++index)
            {
                const auto id = worker * 100 + index;
                EXPECT_TRUE(server::ClientStorage::add(std::make_unique<server::User>(id, "stress")));
                auto held = server::ClientStorage::getClientById(id);
                auto snapshot = server::ClientStorage::getAllClients();
                auto diagnostic = server::ClientStorage::getClientsByIpAddress("stress");
                EXPECT_TRUE(server::ClientStorage::remove(id));
                EXPECT_EQ(held->getId(), id);
                for (const auto& user : snapshot)
                    EXPECT_EQ(user->getIPAddress(), "stress");
                for (const auto& user : diagnostic)
                    EXPECT_EQ(user->getIPAddress(), "stress");
            } });
    for (auto& worker : workers)
        worker.join();
    EXPECT_TRUE(server::ClientStorage::getAllClients().empty());
}

TEST_F(ClientStorageSpecTest, ConcurrentAdmissionsRespectAddressAndTotalLimits)
{
    std::vector<std::thread> workers;
    for (uint64_t index = 0; index < 32; ++index)
    {
        workers.emplace_back([index]
                             { server::ClientStorage::add(
                                       std::make_shared<server::User>(index + 1, "same-address"),
                                       12, 8); });
    }
    for (auto& worker : workers)
        worker.join();
    EXPECT_EQ(server::ClientStorage::getAllClients().size(), 8u);
}
} // namespace
