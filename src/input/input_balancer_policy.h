#pragma once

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

  /// Whether a load balancer response approves that. A fallback source is not from the response.
  inline bool approvesPrivateNames(BalancerResponseKind kind, const std::string & header) {
    return kind == BALANCER_USE_RESPONSE && header == "1";
  }
} // namespace Mist
