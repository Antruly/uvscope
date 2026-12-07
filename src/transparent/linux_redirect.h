#pragma once

#if defined(__linux__)

#include <cstdint>
#include <string>

namespace uvscope {
namespace transparent {

// Installs a nat/output redirect for TCP traffic to the local relay.
//
// `exclude_uid` is the uid uvscope runs as; its outbound connections must not
// be redirected again or every tunneled connection would loop. `target_cidr`
// limits the rule to one destination (used by the smoke test); empty means
// every destination. Requires root (CAP_NET_ADMIN).
bool install_redirect(std::uint16_t relay_port, int exclude_uid,
                      const std::string& target_cidr, std::string* error);

void remove_redirect();

// Original destination of an accepted, redirected socket (SO_ORIGINAL_DST).
bool original_destination(int fd, std::string* host, int* port);

}  // namespace transparent
}  // namespace uvscope

#endif  // __linux__
