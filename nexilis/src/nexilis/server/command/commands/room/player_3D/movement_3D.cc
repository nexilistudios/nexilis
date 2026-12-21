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

#include <nexilis/server/client_storage.hh>
#include <nexilis/server/command/command.hh>
#include <nexilis/server/command/commands.hh>
#include <nexilis/server/gameplay_limits.hh>
#include <nexilis/server/movement.hh>
#include <nexilis/server/room_storage.hh>

#include <chrono>
#include <cmath>

namespace nexilis::server
{

namespace
{
constexpr float kMaxClientMovementDelta = 0.25f;
}

CommandResult ServerImpl::room_player3d_movement(const DefaultArgs& args)
{
    auto& user = args.getUser();
    auto& protocol = args.getProtocol();
    auto messageId = args.getMessageId();
    auto data = args.getData();

    auto payload = Util::removeAmountOfBytesFromVector(data, 3);
    if (payload.size() != 16 && payload.size() != 20)
        return CommandResult::invalid_input;
    auto vec_x = Util::floatFromFront(payload);
    auto vec_y = Util::floatFromFront(Util::removeAmountOfBytesFromVector(payload, 4));
    auto vec_z = Util::floatFromFront(Util::removeAmountOfBytesFromVector(payload, 8));
    auto delta = Util::floatFromFront(Util::removeAmountOfBytesFromVector(payload, 12));
    const float rawYaw = payload.size() == 20
                                 ? Util::floatFromFront(Util::removeAmountOfBytesFromVector(payload, 16))
                                 : 0.0f;
    if (!std::isfinite(vec_x) || !std::isfinite(vec_y) || !std::isfinite(vec_z) ||
        !std::isfinite(delta) || !std::isfinite(rawYaw))
        return CommandResult::invalid_input;

    // Normalize yaw into [-pi, pi] so a client cannot store or broadcast
    // unbounded angles (which break client-side orientation math).
    const float yaw = GameplayLimits::normalizeYaw(rawYaw);
    if (yaw != rawYaw && payload.size() == 20)
    {
        Log::warning("Movement yaw ", rawYaw, " normalized to ", yaw);
    }

    auto room = RoomStorage::getRoomById(user.getRoomId());
    if (!room)
        return CommandResult::failure;
    if (room->hasMovementInputHandler())
    {
        // Games may use the Y input as a compact button mask (up to three
        // bits) while X and Z remain unit movement directions.
        const bool validY = std::abs(vec_y) <= 1.0f ||
                            (vec_y >= 0.0f && vec_y <= 7.0f && std::floor(vec_y) == vec_y);
        if (std::abs(vec_x) > 1.0f || !validY || std::abs(vec_z) > 1.0f)
            return CommandResult::invalid_input;
        return room->onMovementInput(user.getId(), Vector3f(vec_x, vec_y, vec_z), yaw)
                       ? CommandResult::success
                       : CommandResult::invalid_input;
    }
    if (!room->isLegacyClientMovementAllowed())
        return CommandResult::unauthorized;

    if (delta <= 0.0f || delta > kMaxClientMovementDelta)
        return CommandResult::invalid_input;

    // Keep the movement speed inside the configured limit by
    // scaling the velocity down to the maximum.
    const auto& limits = GameplayLimits::get();
    float speed = std::sqrt(vec_x * vec_x + vec_y * vec_y + vec_z * vec_z);
    if (speed > limits.getMaxMovementSpeed())
    {
        float scale = limits.getMaxMovementSpeed() / speed;
        vec_x *= scale;
        vec_y *= scale;
        vec_z *= scale;
        Log::warning("Movement speed ", speed, " clamped to ", limits.getMaxMovementSpeed());
    }
    auto movement_vector = Vector3f(vec_x, vec_y, vec_z);
    try
    {
        // The client sends a movement vector (velocity) together with the
        // frame duration. Displacement for this packet is velocity * delta.
        // Applying it exactly once (instead of via a tick-rate easing loop)
        // guarantees the movement is applied even when delta is shorter than
        // a single server tick.
        auto current_pos = user.getObject3D().getPosition();
        auto new_pos = Vector3f(current_pos.x + movement_vector.x * delta,
                                current_pos.y + movement_vector.y * delta,
                                current_pos.z + movement_vector.z * delta);

        // Keep the resulting position inside the configured
        // world limits: the horizontal coordinates and the
        // height are clamped to the nearest allowed value.
        Vector3f clamped_pos(limits.clampHorizontal(new_pos.x),
                             limits.clampHeight(new_pos.y),
                             limits.clampHorizontal(new_pos.z));
        if (clamped_pos.x != new_pos.x || clamped_pos.y != new_pos.y ||
            clamped_pos.z != new_pos.z)
        {
            Log::warning("Movement to (", new_pos.x, ", ", new_pos.y, ", ", new_pos.z,
                         ") clamped to (", clamped_pos.x, ", ", clamped_pos.y, ", ", clamped_pos.z, ")");
        }

        if (!room->canMove3D(user.getId(), current_pos, clamped_pos))
            return CommandResult::invalid_input;
        if (!user.acceptMovementDuration(std::chrono::steady_clock::now(), delta))
            return CommandResult::invalid_input;

        // Overlap validation: when the room forbids clients from sharing
        // positions, drop this move if the new position would intersect
        // another client. The position is not applied nor broadcast.
        if (!room->isOverlappingAllowed())
        {
            auto dimensions = user.getObject3D().getDimensions();
            for (auto clientId : room->getClients())
            {
                if (clientId == user.getId())
                {
                    continue;
                }
                auto other = ClientStorage::getClientById(clientId);
                if (!other || other->getRoomId() != room->getId())
                {
                    continue;
                }
                auto other_pos = other->getObject3D().getPosition();
                auto other_dimensions = other->getObject3D().getDimensions();

                bool intersects =
                        clamped_pos.x - dimensions.x / 2 < other_pos.x + other_dimensions.x / 2 &&
                        clamped_pos.x + dimensions.x / 2 > other_pos.x - other_dimensions.x / 2 &&
                        clamped_pos.y - dimensions.y / 2 < other_pos.y + other_dimensions.y / 2 &&
                        clamped_pos.y + dimensions.y / 2 > other_pos.y - other_dimensions.y / 2 &&
                        clamped_pos.z - dimensions.z / 2 < other_pos.z + other_dimensions.z / 2 &&
                        clamped_pos.z + dimensions.z / 2 > other_pos.z - other_dimensions.z / 2;
                if (intersects)
                {
                    return CommandResult::success;
                }
            }
        }

        user.getObject3D().setPosition(clamped_pos);
        user.getObject3D().setYaw(yaw);
        std::map<std::string, boost::json::value> params{
                {"x", boost::json::value(clamped_pos.x)},
                {"y", boost::json::value(clamped_pos.y)},
                {"z", boost::json::value(clamped_pos.z)},
                {"yaw", boost::json::value(yaw)},
        };
        auto room_command = Command::createRoomCommand(user.getRoomId(), user, data, params, messageId);
        Command::sendRoomCommand(room_command, user, protocol);
        return CommandResult::success;
    }
    catch (const std::exception& e)
    {
        Log::error("Error with 3D movement: ", e.what());
    }
    catch (...)
    {
        Log::error("Other error with 3D movement");
    }
    return CommandResult::failure;
}

} // namespace nexilis::server
