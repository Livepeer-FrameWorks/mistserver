#include <mist/defines.h>
#include <mist/json.h>
#include <mist/shared_memory.h>
#include <mist/stream.h>
#include <mist/triggers.h>
#include <mist/util.h>

#include <iostream>
#include <unistd.h>

namespace {
  /// A trigger page keeps every configured handler, parameter, default response and stream list
  /// whole, however long: a cut handler runs another program or URL than the configured one.
  int longHandlers() {
    const std::string type = "UNITLONG" + std::to_string(getpid());
    const std::string handler = "/srv/" + std::string(300, 'h') + "/capture_trigger.sh";
    const std::string params = std::string(200, 'p');
    const std::string deflt = std::string(200, 'd');
    JSON::Value handlers;
    JSON::Value entry;
    entry["handler"] = handler;
    entry["sync"] = false;
    entry["params"] = params;
    entry["default"] = deflt;
    for (int i = 0; i < 30; ++i) { entry["streams"].append("stream" + std::to_string(i) + std::string(20, 's')); }
    const std::string lastStream = entry["streams"][29u].asString();
    handlers.append(entry);
    JSON::Value legacy;
    legacy.append("http://localhost:18007/" + std::string(200, 'u'));
    legacy.append(true);
    legacy.append(JSON::fromString("[\"other\"]"));
    handlers.append(legacy);
    // More handlers than a fixed 32 KiB page holds at these lengths.
    for (int i = 0; i < 60; ++i) { handlers.append(entry); }

    char name[NAME_BUFFER_SIZE];
    snprintf(name, NAME_BUFFER_SIZE, SHM_TRIGGER, type.c_str());
    IPC::sharedPage page(name, Triggers::pageSize(handlers), true, false);
    if (!page) {
      std::cerr << "could not create the trigger page" << std::endl;
      return 1;
    }
    Triggers::writePage(page.mapped, page.len, type, handlers);
    Util::RelAccX written(page.mapped, false);
    if (written.getRCount() != handlers.size()) {
      std::cerr << "the trigger page holds " << written.getRCount() << " of " << handlers.size() << " handlers" << std::endl;
      return 1;
    }
    if (std::string(written.getPointer("url", 0)) != handler || std::string(written.getPointer("url", 1)) != legacy[0u].asString()) {
      std::cerr << "the trigger page cut a handler to " << std::string(written.getPointer("url", 0)).size() << " bytes"
                << std::endl;
      return 1;
    }
    if (std::string(written.getPointer("params", 0)) != params || std::string(written.getPointer("default", 0)) != deflt) {
      std::cerr << "the trigger page cut the parameters or default response of a handler" << std::endl;
      return 1;
    }
    if (!Triggers::shouldTrigger(type, lastStream)) {
      std::cerr << "a handler did not fire for the last stream of its list" << std::endl;
      return 1;
    }
    if (Triggers::shouldTrigger(type, "unlisted")) {
      std::cerr << "a handler fired for a stream that is not on its list" << std::endl;
      return 1;
    }
    return 0;
  }
} // namespace

int main() {
  if (Triggers::actionFromString("DENY") != Triggers::ACT_DENY ||
      Triggers::actionFromString("use-configured") != Triggers::ACT_CONFIGURED ||
      Triggers::actionFromString("unknown") != Triggers::ACT_LEGACY) {
    std::cerr << "trigger action parsing failed" << std::endl;
    return 1;
  }
  if (!Triggers::actionAllowed("STREAM_SOURCE", Triggers::ACT_OFFLINE) ||
      Triggers::actionAllowed("PLAY_REWRITE", Triggers::ACT_OFFLINE) ||
      !Triggers::actionAllowed("PLAY_REWRITE", Triggers::ACT_DENY)) {
    std::cerr << "trigger action compatibility failed" << std::endl;
    return 1;
  }
  if (!Triggers::onFailAllowed("PLAY_REWRITE", "deny", true) || !Triggers::onFailAllowed("STREAM_SOURCE", "offline", true) ||
      !Triggers::onFailAllowed("PLAY_REWRITE", "legacy", false) ||
      !Triggers::onFailAllowed("PLAY_REWRITE", "LEGACY", false) || Triggers::onFailAllowed("PLAY_REWRITE", "offline", true) ||
      Triggers::onFailAllowed("PLAY_REWRITE", "deny", false) || Triggers::onFailAllowed("PLAY_REWRITE", "unknown", true)) {
    std::cerr << "trigger onfail validation failed" << std::endl;
    return 1;
  }
  std::string empty;
  Util::sanitizeName(empty);
  if (!empty.empty()) {
    std::cerr << "empty stream name sanitation changed the value" << std::endl;
    return 1;
  }
  return longHandlers();
}
