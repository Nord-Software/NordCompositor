// SPDX-License-Identifier: BSD-3-Clause
#include "session/authorization_credential.h"

#include <cstring>
#include <sys/socket.h>
#include <xkbcommon/xkbcommon.h>

namespace nord::session {

AuthorizationCredential::~AuthorizationCredential()
{
    clear();
}

void AuthorizationCredential::clear()
{
    explicit_bzero(m_bytes.data(), m_bytes.size());
    m_size = m_characters = 0;
}

AuthorizationCredential::Input AuthorizationCredential::append(uint32_t keysym)
{
    char encoded[8] {};
    const int size = xkb_keysym_to_utf8(keysym, encoded, sizeof(encoded)) - 1;
    Input result = Input::Ignored;
    if (size > 0 && static_cast<unsigned char>(encoded[0]) >= 32 && encoded[0] != 127) {
        if (m_size + size > m_bytes.size()) {
            // Never authenticate a truncated prefix.
            clear();
            result = Input::Overflow;
        } else {
            std::memcpy(m_bytes.data() + m_size, encoded, size);
            m_size += size;
            ++m_characters;
            result = Input::Accepted;
        }
    }
    explicit_bzero(encoded, sizeof(encoded));
    return result;
}

void AuthorizationCredential::backspace()
{
    if (!m_size)
        return;
    const auto end = m_size;
    while (--m_size && (m_bytes[m_size] & 0xc0) == 0x80) { }
    explicit_bzero(m_bytes.data() + m_size, end - m_size);
    --m_characters;
}

bool AuthorizationCredential::sendTo(int fd)
{
    if (!m_size)
        return false;
    unsigned char header[] = {static_cast<unsigned char>(m_size >> 8),
                              static_cast<unsigned char>(m_size)};
    iovec parts[] = {{header, sizeof(header)}, {m_bytes.data(), m_size}};
    msghdr message {};
    message.msg_iov = parts;
    message.msg_iovlen = 2;
    const auto expected = static_cast<ssize_t>(sizeof(header) + m_size);
    const auto sent = sendmsg(fd, &message, MSG_NOSIGNAL | MSG_DONTWAIT);
    clear();
    return sent == expected && shutdown(fd, SHUT_WR) == 0;
}

} // namespace nord::session
