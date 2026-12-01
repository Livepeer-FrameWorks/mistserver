#include "../src/input/input_balancer_policy.h"
#include "../src/input/source_rules.h"

#include <mist/shared_memory.h>
#include <mist/stream.h>
#include <mist/util.h>

#include <cstdlib>
#include <cstring>
#include <iostream>
#include <unistd.h>

namespace {
  int fail(const char *message) {
    std::cerr << message << std::endl;
    return 1;
  }

  void removePage(const std::string & name) {
    IPC::sharedPage page(name, 0, false, false);
    if (page) { page.master = true; }
  }

  /// Writes a stream's configuration page the way the controller does, optionally unfinished.
  bool writeStreamConfig(const std::string & name, const JSON::Value & conf, bool finished) {
    removePage(name);
    const std::string packed = conf.toPacked();
    IPC::sharedPage page;
    page.init(name, packed.size() + 100, true, false);
    if (!page) { return false; }
    page.master = false;
    Util::RelAccX acc(page.mapped, false);
    acc.addField("dtsc_data", RAX_DTSC, packed.size());
    if (!finished) { return true; }
    memcpy(acc.getPointer("dtsc_data"), packed.data(), packed.size());
    acc.setRCount(1);
    acc.setEndPos(1);
    acc.setReady();
    return true;
  }
} // namespace

int main() {
  if (Mist::classifyBalancerResponse(false, "", false) != Mist::BALANCER_KEEP_FALLBACK ||
      Mist::classifyBalancerResponse(false, "dtsc://remote/live", false) != Mist::BALANCER_KEEP_FALLBACK ||
      Mist::classifyBalancerResponse(true, "dtsc://127.0.0.1/live", true) != Mist::BALANCER_KEEP_FALLBACK) {
    return fail("failed or local balancer results must retain the configured fallback source");
  }
  if (Mist::classifyBalancerResponse(true, "", false) != Mist::BALANCER_OFFLINE ||
      Mist::classifyBalancerResponse(true, "offline:no active broadcast", false) != Mist::BALANCER_OFFLINE) {
    return fail("empty and explicit offline balancer results must be authoritative");
  }
  if (Mist::classifyBalancerResponse(true, "dtsc://remote/live", false) != Mist::BALANCER_USE_RESPONSE) {
    return fail("a remote balancer result must replace the configured fallback source");
  }

  if (Mist::classifyBalancerSource(false, true, true) != Mist::BALANCER_SOURCE_BOOTABLE ||
      Mist::classifyBalancerSource(true, true, false) != Mist::BALANCER_SOURCE_BOOTABLE) {
    return fail("a source bootable in the current context must be selected");
  }
  if (Mist::classifyBalancerSource(false, false, true) != Mist::BALANCER_SOURCE_PROVIDER_ONLY) {
    return fail("a push/provider-only source must report deliberate offline to a playback attempt");
  }
  if (Mist::classifyBalancerSource(false, false, false) != Mist::BALANCER_SOURCE_UNSUPPORTED ||
      Mist::classifyBalancerSource(true, false, true) != Mist::BALANCER_SOURCE_UNSUPPORTED) {
    return fail("an unsupported source must remain a fallback-eligible startup failure");
  }

  // The load balancer approves private names only for the source that it returns itself.
  if (!Mist::approvesPrivateNames(Mist::BALANCER_USE_RESPONSE, "1")) {
    return fail("the load balancer must be able to approve its source");
  }
  if (Mist::approvesPrivateNames(Mist::BALANCER_KEEP_FALLBACK, "1") || Mist::approvesPrivateNames(Mist::BALANCER_OFFLINE, "1")) {
    return fail("a source that the load balancer did not return must not be approved");
  }
  for (const char *value : {"", "0", "true", "1, 1", " 1"}) {
    if (Mist::approvesPrivateNames(Mist::BALANCER_USE_RESPONSE, value)) {
      return fail("only the exact value approves");
    }
  }

  // An approval counts for one stream.
  const std::string stream = "balancerpolicytest+" + std::to_string(getpid());
  if (Util::privateNamesApproved(stream)) { return fail("nothing is approved by default"); }
  setenv("MIST_PRIVATE_SOURCE_NAMES", stream.c_str(), 1);
  if (!Util::privateNamesApproved(stream)) { return fail("an approved stream must keep its approval"); }
  if (Util::privateNamesApproved(stream + "2") || Util::privateNamesApproved(stream.substr(0, stream.size() - 1)) ||
      Util::privateNamesApproved("")) {
    return fail("an approval must not reach another stream");
  }
  // It counts for one start: a source that is started later, for the same stream, has its own.
  Util::startInput(stream, "unsupported-source://camera.lan/live");
  if (Util::privateNamesApproved(stream)) { return fail("a start must not inherit the approval of an earlier source"); }
  std::map<std::string, std::string> approved;
  approved[Util::PRIVATE_NAMES_OVERRIDE] = "1";
  Util::startInput(stream, "unsupported-source://camera.lan/live", true, false, approved);
  if (getenv("MIST_PRIVATE_SOURCE_NAMES")) { return fail("the approval of a start must not stay behind"); }

  // Without a readable configuration a source's name may not be private, whatever the stream is.
  for (const std::string & name :
       {std::string("srcrules") + std::to_string(getpid()), std::string("srcrules") + std::to_string(getpid()) + "+one"}) {
    const std::string page = "/MstSCnf" + name.substr(0, name.find('+'));
    if (!Mist::needsPublicSourceName(name, Util::getStreamConfig(name))) {
      return fail("a stream without configuration must need a public source name");
    }
    JSON::Value conf;
    conf["source"] = "https://origin.example.com/a.m3u8";
    // A reader waits ten seconds for an unfinished page, so only one stream tries that.
    if (name.find('+') == std::string::npos) {
      if (!writeStreamConfig(page, conf, false)) { return fail("could not write a configuration page"); }
      if (!Mist::needsPublicSourceName(name, Util::getStreamConfig(name))) {
        return fail("a stream with an unfinished configuration must need a public source name");
      }
    }
    if (!writeStreamConfig(page, conf, true)) { return fail("could not write a configuration page"); }
    if (Mist::needsPublicSourceName(name, Util::getStreamConfig(name))) {
      return fail("a stream whose configuration allows private source names must keep them");
    }
    conf["public_source_names"] = true;
    if (!writeStreamConfig(page, conf, true)) { return fail("could not write a configuration page"); }
    if (!Mist::needsPublicSourceName(name, Util::getStreamConfig(name))) {
      return fail("a stream whose configuration refuses private source names must need a public one");
    }
    setenv("MIST_PRIVATE_SOURCE_NAMES", name.c_str(), 1);
    if (Mist::needsPublicSourceName(name, Util::getStreamConfig(name))) {
      return fail("an approved start must be allowed a private source name");
    }
    removePage(page);
    if (Mist::needsPublicSourceName(name, Util::getStreamConfig(name))) {
      return fail("an approved start must not depend on the configuration");
    }
    unsetenv("MIST_PRIVATE_SOURCE_NAMES");
    if (!Mist::needsPublicSourceName(name, Util::getStreamConfig(name))) {
      return fail("a stream whose configuration was removed must need a public source name");
    }
  }
  JSON::Value empty;
  empty.null();
  if (!Mist::needsPublicSourceName("stream", empty)) { return fail("nothing is not a configuration"); }
  if (Mist::needsPublicSourceName("", empty)) {
    return fail("a conversion without a stream has no configuration to read");
  }

  return 0;
}
