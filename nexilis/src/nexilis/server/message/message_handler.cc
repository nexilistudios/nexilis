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

#include <nexilis/server/message/auth_message.hh>
#include <nexilis/server/message/error_message.hh>
#include <nexilis/server/message/message_handler.hh>

#include <nexilis/server/client_storage.hh>
#include <nexilis/server/command/command.hh>
#include <nexilis/server/config.hh>
#include <nexilis/server/room_storage.hh>
#include <nexilis/server/server_config.hh>
#include <nexilis/server/server_json.hh>

#include <nexilis/command_type.hh>
#include <nexilis/logger/log.hh>
#include <nexilis/message_auth.hh>

#include <nexilis/util.hh>

#include <algorithm>
#include <chrono>

namespace nexilis::server
{

namespace
{
constexpr unsigned kMaxPassphraseAuthFailures = 5;
constexpr auto kPassphraseAuthWindow = std::chrono::minutes(10);
constexpr size_t kMaxTrackedPassphraseAuthAddresses = 4096;
constexpr unsigned kMaxRegistrationsPerAddress = 20;
constexpr auto kRegistrationWindow = std::chrono::minutes(1);
constexpr size_t kMaxTrackedRegistrationAddresses = 4096;
} // namespace

MessageHandler::MessageHandler()
    : NxClass("server::MessageHandler")
{
}

bool MessageHandler::acceptRegistration(const std::string& address,
                                        const std::function<bool()>& publish)
{
    const auto now = std::chrono::steady_clock::now();
    std::lock_guard lock(m_registrationState->mutex);
    auto& attempts = m_registrationState->byAddress;
    auto it = attempts.find(address);
    if (it != attempts.end() && now - it->second.windowStart >= kRegistrationWindow)
    {
        attempts.erase(it);
        it = attempts.end();
    }
    if (it != attempts.end() && it->second.count >= kMaxRegistrationsPerAddress)
        return false;
    if (!publish())
        return false;
    if (it != attempts.end())
    {
        ++it->second.count;
        return true;
    }
    if (attempts.size() >= kMaxTrackedRegistrationAddresses)
    {
        std::erase_if(attempts, [now](const auto& entry)
                      { return now - entry.second.windowStart >= kRegistrationWindow; });
        if (attempts.size() >= kMaxTrackedRegistrationAddresses)
        {
            auto oldest = std::min_element(
                    attempts.begin(), attempts.end(),
                    [](const auto& left, const auto& right)
                    { return left.second.windowStart < right.second.windowStart; });
            attempts.erase(oldest);
            if (++m_registrationState->evictions % 256 == 1)
                Log::warning(header(), "Registration address table saturated; evicted oldest entry");
        }
    }
    attempts.emplace(address, RegistrationState::Attempt{now, 1});
    return true;
}

bool MessageHandler::acceptHandshakeMessageId(const std::string& address, uint64_t id)
{
    std::lock_guard lock(m_handshakeReplayWindow->mutex);
    auto& window = m_handshakeReplayWindow->byAddress;

    auto it = window.find(address);
    if (it == window.end())
    {
        if (window.size() >= 4096)
        {
            window.erase(window.begin());
            if (++m_handshakeReplayWindow->evictions % 256 == 1)
                Log::warning(header(), "Handshake replay window saturated; evicted an entry");
        }
        it = window.emplace(address, HandshakeReplayWindow::Attempt{}).first;
    }

    auto& attempt = it->second;
    if (std::find(attempt.order.begin(), attempt.order.end(), id) != attempt.order.end())
        return false;
    attempt.order.push_back(id);
    if (attempt.order.size() > 1024)
        attempt.order.pop_front();
    return true;
}

// Payload handled by this class:
// Client id 8 bytes
// Message id 8 bytes
// Command bytes (at least 2 bytes), second parameter of MessageHandler::Message.

std::unique_ptr<BaseMessage> MessageHandler::readMessage(std::string address, const nx_data& payload, ServerConfig* authentication)
{
    Log::debug(header(), "Payload size: ", payload.size());

    // A protected handshake begins with a zero client ID. Short or malformed
    // frames are rejected by the account-handshake parser below.
    uint64_t clientId = 0;
    if (payload.size() >= sizeof(uint64_t))
    {
        clientId = Util::uint64FromFront(payload);
    }

    // Reject a zero client id in every mode except password_protected, default_mode, and tls:
    // in password_protected the account handshake has no assigned ID yet, and
    // in default_mode and tls modes the client has not been assigned an id
    // yet and sends a "getting client_id" handshake to learn it.
    if (clientId == 0 && authentication->getMode() != AuthenticationMode::password_protected &&
        authentication->getMode() != AuthenticationMode::default_mode &&
        authentication->getMode() != AuthenticationMode::tls)
    {
        Log::error(header(), "Client id is zero");
        return std::make_unique<ErrorMessage>(address, ErrorMessage::Type::client_id_failure);
    }

    // Authentication modes that never admit a client must not allocate a User.
    if (authentication->getMode() == AuthenticationMode::empty)
        return std::make_unique<ErrorMessage>(address, ErrorMessage::Type::empty_authentication_mode);
    if (authentication->getMode() == AuthenticationMode::admin_access ||
        authentication->getMode() == AuthenticationMode::root_access)
    {
        return std::make_unique<ErrorMessage>(address, ErrorMessage::Type::not_implemented);
    }

    // Unknown identifiers are not users until their handshake succeeds.
    auto user = ClientStorage::getClientById(clientId);
    const bool newUser = !user;
    std::string accountId;
    bool priorityAdmission = false;
    auto createUser = [&]() -> bool
    {
        uint64_t newId = Util::getRandomUint64();
        user = std::make_shared<User>(newId, address, accountId, priorityAdmission);
        Log::info(header(), "Created new user: ", newId);
        auto username = Util::getRandomString(10);
        user->setUsername(username);
        return true;
    };
    auto publishUser = [&](bool accountMode) -> bool
    {
        return acceptRegistration(address, [&]()
                                  {
                                      if (accountMode)
                                          return ClientStorage::addWithAccountLimit(
                                                  user, authentication->getMaxSessionsPerAccount(),
                                                  authentication->getMaxClients(),
                                                  authentication->getMaxSessionsPerAddress(),
                                                  authentication->getReservedClientSlots());
                                      return ClientStorage::add(
                                              user, authentication->getMaxClients(),
                                              authentication->getMaxSessionsPerAddress(),
                                              authentication->getReservedClientSlots()); });
    };

    auto authenticatedMessage = [&]() -> std::unique_ptr<BaseMessage>
    {
        nx_data verified;
        if (!message_auth::verify(payload, user->getUdpToken(), verified))
        {
            Log::warning(header(), "Rejected request with an invalid session MAC");
            return nullptr;
        }
        nx_data idBytes(verified.begin() + 8, verified.begin() + 16);
        if (!user->acceptMessageId(Util::uint64FromFront(idBytes)))
        {
            Log::warning(header(), "Rejected duplicate or stale message ID");
            return nullptr;
        }

        // Drop excess authenticated traffic before parsing or dispatching it.
        // The token bucket allows a one-second burst at the configured rate.
        // ServerConfig and User both enforce a positive minimum rate.
        const float maxCommandRate = authentication->getMaxCommandRate();
        if (!user->acceptCommand(std::chrono::steady_clock::now(), maxCommandRate, maxCommandRate))
        {
            Log::debug(header(), "Dropped command over the per-client rate limit");
            return nullptr;
        }

        return std::make_unique<Message>(handlePayload(verified, user, address));
    };

    switch (authentication->getMode())
    {
        case AuthenticationMode::empty:
            return std::make_unique<ErrorMessage>(address, ErrorMessage::Type::empty_authentication_mode);
        case AuthenticationMode::default_mode:
        case AuthenticationMode::tls:
        {
            if (!newUser)
            {
                // Registered client: process the payload as a normal command.
                return authenticatedMessage();
            }

            // A new passwordless session is created only for the canonical
            // getting/client_id handshake, not arbitrary unknown payloads.
            if (clientId != 0 || payload.size() != 19 ||
                payload[16] != static_cast<uint8_t>(CommandType::getting) ||
                payload[17] != 0 || payload[18] != 0)
                return nullptr;

            // Reject replayed handshake frames: track the message ID in the
            // per-address handshake replay window so a captured handshake
            // cannot be used to create duplicate users.
            nx_data handshakeIdBytes(payload.begin() + 8, payload.begin() + 16);
            if (!acceptHandshakeMessageId(address, Util::uint64FromFront(handshakeIdBytes)))
            {
                Log::warning(header(), "Rejected replayed passwordless handshake from ", address);
                return nullptr;
            }

            // Brand new client. Register it so its client id stays stable and
            // hand its id back through the same AuthMessage handshake used by
            // password_protected mode (no credentials are verified here).
            if (!createUser())
                return nullptr;
            user->setCommonAccess(true);
            if (!publishUser(false))
                return nullptr;
            Log::info(header(), "Accepted passwordless client from ", address);

            // This message is equal to Packet::getId (without client id):
            // a "getting" / "client_id" command that delivers the assigned id.
            // The session port is negotiated separately by the transport
            // (e.g. Boost TCP opens a switched session port after auth).
            nx_data message{1, 0, 0};
            auto idBytes = Util::convertToByteVector(user->getId());
            for (auto&& byte : idBytes)
            {
                message.emplace_back(byte);
            }
            std::vector<nx_data> test{message};

            auto new_message_id = Util::getRandomUint64();
            BaseMessage::Data base_data(new_message_id, address, user);
            return std::make_unique<AuthMessage>(std::move(base_data), test);
        }
        case AuthenticationMode::admin_access:
        case AuthenticationMode::root_access:
        {
            Log::error(header(), "Not implemented!");
            return std::make_unique<ErrorMessage>(address, ErrorMessage::Type::not_implemented);
        }
        case AuthenticationMode::password_protected:
        {
            if (!newUser)
            {
                if (user->hasCommonAccess())
                {
                    Log::debug(header(), "Message from known user");
                    return authenticatedMessage();
                }
                // Message from verified client that has no access.
                else
                {
                    Log::error(header(), "Message from verified client that has no access");
                    return std::make_unique<ErrorMessage>(address, ErrorMessage::Type::no_access);
                }
            }
            else
            {
                const auto& authenticator = authentication->getAccountAuthenticator();
                if (!authenticator)
                {
                    Log::error(header(), "Protected mode requires an account authenticator");
                    return std::make_unique<ErrorMessage>(address, ErrorMessage::Type::authentication_error);
                }
                // Only accept an account handshake from unidentified clients.
                // Failed attempts are shared by source address across reconnects to
                // this server instance so the shared passphrase cannot be
                // brute-forced at line speed.
                bool blocked = false;
                {
                    const auto now = std::chrono::steady_clock::now();
                    std::lock_guard lock(m_passphraseAuthState->mutex);
                    auto& attempts = m_passphraseAuthState->byAddress;
                    auto it = attempts.find(address);
                    if (it != attempts.end() && now - it->second.firstFailure >= kPassphraseAuthWindow)
                    {
                        attempts.erase(it);
                        it = attempts.end();
                    }
                    if (it != attempts.end() && it->second.failures >= kMaxPassphraseAuthFailures)
                    {
                        blocked = true;
                    }
                }

                if (blocked)
                {
                    Log::warning(header(), "Too many failed passphrase attempts from ", address);
                    return std::make_unique<ErrorMessage>(address, ErrorMessage::Type::authentication_error);
                }

                // A distinct private credential identifies each stable account.
                // The 8-byte zero ID, NXAC marker, and 8-byte handshake ID
                // identify this first frame.
                bool accepted = false;
                if (payload.size() >= 23 &&
                    std::all_of(payload.begin(), payload.begin() + 8,
                                [](uint8_t byte)
                                { return byte == 0; }) &&
                    std::equal(payload.begin() + 8, payload.begin() + 12, "NXAC"))
                {
                    const std::size_t passwordLength = payload[20];
                    const std::size_t accountLength = payload[21];
                    const std::size_t credentialLength = payload[22];
                    if (accountLength > 0 && credentialLength > 0 &&
                        payload.size() == 23 + passwordLength + accountLength + credentialLength)
                    {
                        // Claim the nonce before credential checks so a replay
                        // cannot invoke the account authenticator again.
                        nx_data handshakeIdBytes(payload.begin() + 12, payload.begin() + 20);
                        if (!acceptHandshakeMessageId(address, Util::uint64FromFront(handshakeIdBytes)))
                        {
                            Log::warning(header(), "Rejected replayed password-protected handshake from ", address);
                            return nullptr;
                        }

                        const auto passwordEnd = payload.begin() + 23 + passwordLength;
                        const nx_data password(payload.begin() + 23, passwordEnd);
                        accountId.assign(passwordEnd, passwordEnd + accountLength);
                        const std::string credential(passwordEnd + accountLength, payload.end());
                        if (Util::constantTimeEquals(authentication->getPassphrase(), password))
                        {
                            try
                            {
                                accepted = authenticator(accountId, credential);
                            }
                            catch (...)
                            {
                                Log::error(header(), "Account authenticator failed");
                            }
                        }
                    }
                }

                if (accepted)
                {
                    if (const auto& predicate = authentication->getPriorityAccountPredicate())
                    {
                        try
                        {
                            priorityAdmission = predicate(accountId);
                        }
                        catch (...)
                        {
                            Log::error(header(), "Priority account predicate failed");
                            return std::make_unique<ErrorMessage>(
                                    address, ErrorMessage::Type::authentication_error);
                        }
                    }
                    if (!createUser())
                        return std::make_unique<ErrorMessage>(address, ErrorMessage::Type::authentication_error);
                    Log::info(header(), "Correct password by user ", user->getId());

                    user->setCommonAccess(true);

                    const bool published = publishUser(true);
                    if (!published)
                        return std::make_unique<ErrorMessage>(address, ErrorMessage::Type::authentication_error);

                    {
                        std::lock_guard lock(m_passphraseAuthState->mutex);
                        m_passphraseAuthState->byAddress.erase(address);
                    }

                    // This message is equal to Packet::getId (without client id).
                    // The session port is negotiated separately by the
                    // transport (e.g. Boost TCP opens a switched session
                    // port after auth completes).
                    nx_data message{1, 0, 0};
                    auto idBytes = Util::convertToByteVector(user->getId());
                    for (auto&& byte : idBytes)
                    {
                        message.emplace_back(byte);
                    }
                    std::vector<nx_data> test{message};

                    auto new_message_id = Util::getRandomUint64();
                    BaseMessage::Data base_data(new_message_id, address, user);
                    return std::make_unique<AuthMessage>(std::move(base_data), test);
                }
                else
                {
                    const auto now = std::chrono::steady_clock::now();
                    {
                        std::lock_guard lock(m_passphraseAuthState->mutex);
                        auto& attempts = m_passphraseAuthState->byAddress;
                        auto it = attempts.find(address);
                        if (it != attempts.end() &&
                            now - it->second.firstFailure >= kPassphraseAuthWindow)
                            it = attempts.erase(it);
                        if (it != attempts.end())
                        {
                            ++it->second.failures;
                        }
                        else
                        {
                            if (attempts.size() >= kMaxTrackedPassphraseAuthAddresses)
                                std::erase_if(attempts, [now](const auto& entry)
                                              { return now - entry.second.firstFailure >= kPassphraseAuthWindow; });
                            if (attempts.size() >= kMaxTrackedPassphraseAuthAddresses)
                            {
                                // Preserve locked addresses when possible. A
                                // full table must not reject valid credentials
                                // from an address that has no failure record.
                                auto oldest = attempts.end();
                                for (auto candidate = attempts.begin(); candidate != attempts.end(); ++candidate)
                                {
                                    if (oldest == attempts.end() ||
                                        (oldest->second.failures >= kMaxPassphraseAuthFailures &&
                                         candidate->second.failures < kMaxPassphraseAuthFailures) ||
                                        ((candidate->second.failures >= kMaxPassphraseAuthFailures) ==
                                                 (oldest->second.failures >= kMaxPassphraseAuthFailures) &&
                                         candidate->second.firstFailure < oldest->second.firstFailure))
                                        oldest = candidate;
                                }
                                attempts.erase(oldest);
                                if (++m_passphraseAuthState->evictions % 256 == 1)
                                    Log::warning(header(), "Passphrase failure table saturated; evicted an old address");
                            }
                            attempts.emplace(address, PassphraseAuthState::Attempt{now, 1});
                        }
                    }
                    Log::error(header(), "Authentication error: incorrect password");
                    return std::make_unique<ErrorMessage>(address, ErrorMessage::Type::authentication_error);
                }
            }
        }
        default:
        {
            Log::error(header(), "Missing authentication mode");
            return std::make_unique<ErrorMessage>(address, ErrorMessage::Type::missing_authentication_mode);
        }
    }
}

Message MessageHandler::handlePayload(const nx_data& payload, std::shared_ptr<User> user, const std::string& address)
{
    // Vector without client id (8 bytes).
    auto vectorWithoutClientId = Util::removeAmountOfBytesFromVector(payload, 8);

    // Next eight bytes is the message id.
    uint64_t messageId = Util::uint64FromFront(vectorWithoutClientId);

    // Vector without message id (8 bytes).
    auto messageVector = Util::removeAmountOfBytesFromVector(vectorWithoutClientId, 8);

    BaseMessage::Data base_data(messageId, address, user);
    return Message(std::move(base_data), messageVector);
}

} // namespace nexilis::server
