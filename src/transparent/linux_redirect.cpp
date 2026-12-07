#include "transparent/linux_redirect.h"

#if defined(__linux__)

#include <arpa/inet.h>
#include <linux/netfilter_ipv4.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

namespace uvscope {
namespace transparent {
namespace {

// Runs `nft -f <script>` and returns its combined output. `status` receives
// pclose()'s exit status (-1 when nft could not be started).
std::string run_nft(const std::string& script, int* status) {
  char path[] = "/tmp/uvscope-nft-XXXXXX";
  const int fd = mkstemp(path);
  if (fd < 0) {
    if (status) *status = -1;
    return "cannot create a temporary nft script";
  }
  const ssize_t written =
      write(fd, script.data(), script.size());
  close(fd);
  if (written != static_cast<ssize_t>(script.size())) {
    unlink(path);
    if (status) *status = -1;
    return "cannot write the nft script";
  }
  const std::string command = std::string("nft -f ") + path + " 2>&1";
  std::string output;
  FILE* pipe = popen(command.c_str(), "r");
  if (pipe == nullptr) {
    unlink(path);
    if (status) *status = -1;
    return "cannot run nft";
  }
  char buffer[512];
  for (;;) {
    const std::size_t count = fread(buffer, 1, sizeof(buffer), pipe);
    if (count == 0) break;
    output.append(buffer, count);
  }
  if (status) *status = pclose(pipe);
  unlink(path);
  return output;
}

}  // namespace

bool install_redirect(std::uint16_t relay_port, int exclude_uid,
                      const std::string& target_cidr, std::string* error) {
  // Replacing the table: the delete fails when it does not exist yet, so it is
  // a separate run whose failure is expected.
  int status = 0;
  (void)run_nft("delete table ip uvscope_transparent\n", &status);

  std::string script = "table ip uvscope_transparent {\n"
                       "  chain output {\n"
                       "    type nat hook output priority -150; policy accept;\n";
  if (exclude_uid >= 0) {
    script += "    meta skuid " + std::to_string(exclude_uid) + " return\n";
  }
  script += "    ip daddr 127.0.0.0/8 return\n";
  script += "    tcp dport " + std::to_string(relay_port) + " return\n";
  if (!target_cidr.empty()) {
    script += "    ip daddr " + target_cidr +
              " meta l4proto tcp redirect to :" +
              std::to_string(relay_port) + "\n";
  } else {
    script += "    meta l4proto tcp redirect to :" +
              std::to_string(relay_port) + "\n";
  }
  script += "  }\n"
            "}\n";

  const std::string output = run_nft(script, &status);
  if (status != 0) {
    if (error) {
      *error = "nft could not install the redirect";
      if (!output.empty()) *error += ": " + output;
    }
    return false;
  }
  return true;
}

void remove_redirect() {
  int status = 0;
  (void)run_nft("delete table ip uvscope_transparent\n", &status);
}

bool original_destination(int fd, std::string* host, int* port) {
  if (fd < 0 || host == nullptr || port == nullptr) return false;
  sockaddr_in address{};
  socklen_t length = sizeof(address);
  if (getsockopt(fd, SOL_IP, SO_ORIGINAL_DST, &address, &length) != 0) {
    return false;
  }
  char text[INET_ADDRSTRLEN]{};
  if (inet_ntop(AF_INET, &address.sin_addr, text, sizeof(text)) == nullptr) {
    return false;
  }
  *host = text;
  *port = ntohs(address.sin_port);
  return true;
}

}  // namespace transparent
}  // namespace uvscope

#endif  // __linux__
