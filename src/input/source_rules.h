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
} // namespace Mist
