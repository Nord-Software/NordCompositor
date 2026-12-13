// SPDX-License-Identifier: BSD-3-Clause
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>

namespace nord::session {

// Matches nord-admin-authenticate-fd. Only the character count goes to the
// embedded view. In particular, neither text undo nor the clipboard sees it.
class AuthorizationCredential
{
public:
    AuthorizationCredential() = default;
    AuthorizationCredential(const AuthorizationCredential &) = delete;
    AuthorizationCredential &operator=(const AuthorizationCredential &) = delete;
    ~AuthorizationCredential();

    size_t characters() const { return m_characters; }
    enum class Input { Ignored, Accepted, Overflow };
    Input append(uint32_t keysym);
    void backspace();
    void clear();
    bool sendTo(int fd);

private:
    std::array<char, 1024> m_bytes {};
    size_t m_size = 0;
    size_t m_characters = 0;
};

} // namespace nord::session
