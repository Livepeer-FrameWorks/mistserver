#pragma once

#include <cstdlib>
#include <string>

namespace Mist {
  enum BalancerResponseKind { BALANCER_KEEP_FALLBACK, BALANCER_OFFLINE, BALANCER_USE_RESPONSE };

  inline BalancerResponseKind classifyBalancerResponse(bool requestSucceeded, const std::string & response, bool responseIsLocal) {
    if (!requestSucceeded) { return BALANCER_KEEP_FALLBACK; }
    if (response.empty() || response.compare(0, 8, "offline:") == 0) { return BALANCER_OFFLINE; }
    if (responseIsLocal) { return BALANCER_KEEP_FALLBACK; }
    return BALANCER_USE_RESPONSE;
  }

  enum BalancerSourceKind { BALANCER_SOURCE_BOOTABLE, BALANCER_SOURCE_PROVIDER_ONLY, BALANCER_SOURCE_UNSUPPORTED };

  inline BalancerSourceKind classifyBalancerSource(bool providerContext, bool bootableInContext, bool bootableAsProvider) {
    if (bootableInContext) { return BALANCER_SOURCE_BOOTABLE; }
    if (!providerContext && bootableAsProvider) { return BALANCER_SOURCE_PROVIDER_ONLY; }
    return BALANCER_SOURCE_UNSUPPORTED;
  }

  /// Response header with which a load balancer lets the name of the source it returns resolve to
  /// a private address. It is not part of the source, so whoever chose the source cannot add it.
  static const char *const PRIVATE_NAMES_HEADER = "X-Private-Source-Names";

  /// Passes the load balancer's approval on to the input that is started for this stream, or
  /// clears an earlier one. A fallback source did not come from the load balancer.
  inline void passPrivateNamesApproval(const std::string & stream, BalancerResponseKind kind, const std::string & header) {
    // Child processes inherit the variable, so it names the stream that it is for.
    if (stream.size() && kind == BALANCER_USE_RESPONSE && header == "1") {
      setenv("MIST_PRIVATE_SOURCE_NAMES", stream.c_str(), 1);
    } else {
      unsetenv("MIST_PRIVATE_SOURCE_NAMES");
    }
  }

  /// Whether the load balancer approved private names for this stream's source.
  inline bool privateNamesApproved(const std::string & stream) {
    const char *approved = getenv("MIST_PRIVATE_SOURCE_NAMES");
    return approved && stream.size() && stream == approved;
  }
} // namespace Mist
