#pragma once

#include <mist/json.h>
#include <mist/triggers.h>

#include <string>

namespace Controller {
  inline bool validateTriggerOnFailConfig(const JSON::Value & triggers, std::string & error) {
    error.clear();
    if (!triggers.isObject()) { return true; }
    jsonForEachConst (triggers, triggerIt) {
      if (!triggerIt->isArray()) { continue; }
      jsonForEachConst (*triggerIt, handlerIt) {
        if (!handlerIt->isObject() || !handlerIt->isMember("onfail") || (*handlerIt)["onfail"].isNull() ||
            !(*handlerIt)["onfail"].asStringRef().size()) {
          continue;
        }
        const std::string & configured = (*handlerIt)["onfail"].asStringRef();
        if (!Triggers::onFailAllowed(triggerIt.key(), configured, (*handlerIt)["sync"].asBool())) {
          error = "Invalid onfail action '" + configured + "' for " + triggerIt.key() + " trigger";
          return false;
        }
      }
    }
    return true;
  }

  /// Hides the query of every trigger handler in a configuration that is shown instead of stored,
  /// because it can hold the secret by which a handler knows this server.
  inline void hideTriggerQueries(JSON::Value & config) {
    if (!config.isMember("triggers")) { return; }
    jsonForEach (config["triggers"], triggerIt) {
      jsonForEach (*triggerIt, handlerIt) {
        JSON::Value & handler = handlerIt->isArray() ? (*handlerIt)[0u] : (*handlerIt)["handler"];
        const std::string url = handler.asString();
        const size_t query = url.find('?');
        if (url.find("://") != std::string::npos && query != std::string::npos) {
          handler = url.substr(0, query) + "?(hidden)";
        }
      }
    }
  }
} // namespace Controller
