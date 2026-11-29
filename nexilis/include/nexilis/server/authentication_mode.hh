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

#ifndef NEXILIS_SERVER_AUTHETICATION_MODE_HH
#define NEXILIS_SERVER_AUTHETICATION_MODE_HH

namespace nexilis::server
{

enum class AuthenticationMode
{
    // Unset mode; rejects new clients.
    empty,
    // Passwordless plaintext connection ("default" is a C++ keyword).
    default_mode,
    // Passwordless TLS connection with a server certificate.
    tls,
    password_protected,
    admin_access,
    root_access
};

} // namespace nexilis::server

#endif
