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

#ifndef NEXILIS_SERVER_ROOM_LIMITS_HH
#define NEXILIS_SERVER_ROOM_LIMITS_HH

#include <nexilis/nexilis_constants.hh>

#include <cstddef>
#include <functional>
#include <string>
#include <string_view>
#include <unordered_set>
#include <utility>

namespace nexilis::server
{

/// Limits the server enforces on client-created rooms and room resources. Every limit has a default
/// and is configurable through the server's ServerConfig.
class RoomLimits
{
public:
    /// Maximum number of rooms the server keeps at once.
    void setMaxRooms(std::size_t maxRooms)
    {
        m_maxRooms = maxRooms;
    }
    std::size_t getMaxRooms() const
    {
        return m_maxRooms;
    }

    /// Maximum number of rooms one client may create.
    void setMaxRoomsPerClient(std::size_t maxRoomsPerClient)
    {
        m_maxRoomsPerClient = maxRoomsPerClient;
    }
    std::size_t getMaxRoomsPerClient() const
    {
        return m_maxRoomsPerClient;
    }

    /// Maximum ObjectsPerRoom; zero rejects client requests for this resource.
    void setMaxObjectsPerRoom(std::size_t value)
    {
        m_maxObjectsPerRoom = value;
    }
    std::size_t getMaxObjectsPerRoom() const
    {
        return m_maxObjectsPerRoom;
    }

    /// Maximum GameItemsPerRoom; zero rejects client requests for this resource.
    void setMaxGameItemsPerRoom(std::size_t value)
    {
        m_maxGameItemsPerRoom = value;
    }
    std::size_t getMaxGameItemsPerRoom() const
    {
        return m_maxGameItemsPerRoom;
    }

    /// Maximum UsernameLength; zero rejects client requests for this resource.
    void setMaxUsernameLength(std::size_t value)
    {
        m_maxUsernameLength = value;
    }
    std::size_t getMaxUsernameLength() const
    {
        return m_maxUsernameLength;
    }

    /// Additional policy for client-requested usernames. The library always
    /// rejects empty names, NUL bytes, and control characters before calling
    /// this validator. The account ID is empty for unauthenticated sessions.
    using UsernameValidator = std::function<bool(std::string_view, std::string_view)>;
    void setUsernameValidator(UsernameValidator validator)
    {
        m_usernameValidator = std::move(validator);
    }
    const UsernameValidator& getUsernameValidator() const
    {
        return m_usernameValidator;
    }

    /// Names clients may not set for themselves. Comparisons are
    /// case-insensitive for ASCII names; server code may still assign them.
    /// `admin`, `server`, and `system` are reserved by default. The setter
    /// replaces the default set, so include those names to keep the policy.
    void setReservedUsernames(std::unordered_set<std::string> names)
    {
        m_reservedUsernames = std::move(names);
    }
    void addReservedUsername(std::string name)
    {
        m_reservedUsernames.insert(std::move(name));
    }
    const std::unordered_set<std::string>& getReservedUsernames() const
    {
        return m_reservedUsernames;
    }

    /// Reject usernames already used by another live client. Comparison is
    /// case-insensitive for ASCII names. Enabled by default; applications can
    /// disable it only when duplicate display names are intentional.
    void setUsernamesUnique(bool unique)
    {
        m_usernamesUnique = unique;
    }
    bool areUsernamesUnique() const
    {
        return m_usernamesUnique;
    }

    /// Whether the limits the static command handlers enforce have been
    /// bound to a live configuration.
    static bool isInitialized()
    {
        return m_limits != nullptr;
    }

    /// Bind the limits the static command handlers enforce. The pointer is
    /// refreshed on every dispatch so a fresh Command does not leave handlers
    /// reading a destroyed configuration's limits.
    static void _initialize(const RoomLimits& limits)
    {
        m_limits = &limits;
    }

    /// The limits the static command handlers enforce, or the defaults when
    /// no configuration has been bound yet.
    static const RoomLimits& get()
    {
        static const RoomLimits defaults;
        return m_limits ? *m_limits : defaults;
    }

private:
    std::size_t m_maxRooms = NEXILIS_DEFAULT_MAX_ROOMS;
    std::size_t m_maxRoomsPerClient = NEXILIS_DEFAULT_MAX_ROOMS_PER_CLIENT;

    std::size_t m_maxObjectsPerRoom = 1024;
    std::size_t m_maxGameItemsPerRoom = 1024;
    std::size_t m_maxUsernameLength = 64;
    UsernameValidator m_usernameValidator;
    std::unordered_set<std::string> m_reservedUsernames{"admin", "server", "system"};
    bool m_usernamesUnique = true;

    static inline const RoomLimits* m_limits = nullptr;
};

} // namespace nexilis::server

#endif
