#pragma once
#include <mist/json.h>
#include <mist/stream.h>

#include <string>

namespace Mist {
  /// Whether the name of this stream's source may only resolve to public addresses. rules is what
  /// Util::getStreamConfig returned: an object with at least a source, or nothing when the
  /// configuration could not be read.
  inline bool needsPublicSourceName(const std::string & stream, const JSON::Value & rules) {
    // A conversion without a stream was started by hand.
    if (stream.empty() || Util::privateNamesApproved(stream)) { return false; }
    // A configuration page is missing while it is replaced, for example. That allows nothing.
    if (!rules.isObject() || !rules.isMember("source")) { return true; }
    return rules.isMember("public_source_names") && rules["public_source_names"].asBool();
  }

  /// The addresses and ranges that the source of this stream may not connect to, as text for
  /// HTTP::restrictToSource, which refuses every address when it cannot read them. rules is what
  /// Util::getStreamConfig returned.
  inline std::string deniedSourceRanges(const std::string & stream, const JSON::Value & rules) {
    // Only a stream that is configured has the option, and its page can be withdrawn. What it
    // refused is not known then.
    if (!rules.isObject() || !rules.isMember("source")) {
      return stream.size() && Util::streamConfigWithdrawn(stream) ? "unknown" : "";
    }
    if (!rules.isMember("source_denied_cidrs")) { return ""; }
    const JSON::Value & denied = rules["source_denied_cidrs"];
    return denied.isString() ? denied.asString() : denied.toString();
  }
} // namespace Mist
