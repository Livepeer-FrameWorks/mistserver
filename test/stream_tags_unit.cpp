#include <mist/defines.h>
#include <mist/shared_memory.h>
#include <mist/stream.h>
#include <mist/triggers.h>
#include <mist/util.h>

#include <cstdio>
#include <cstring>
#include <string>
#include <unistd.h>

// A stream's tags come from the controller's stream state page, or from the stream's configuration
// page. When neither can be read the tags are unknown, which is not the same as having none: a
// trigger filtered on a tag fires (its handler decides), a negated tag filter does not exclude the
// stream, and a token limited to a tag does not match it.

namespace {
  int failures = 0;

  void check(bool ok, const char *message) {
    if (ok) { return; }
    fprintf(stderr, "FAIL: %s\n", message);
    ++failures;
  }

  void writeStreamConfig(const std::string & name, const JSON::Value & tags, IPC::sharedPage & page) {
    JSON::Value conf;
    conf["name"] = name;
    conf["source"] = "push://";
    if (!tags.isNull()) { conf["tags"] = tags; }
    const std::string packed = conf.toPacked();
    char pageName[NAME_BUFFER_SIZE];
    snprintf(pageName, NAME_BUFFER_SIZE, SHM_STREAM_CONF, name.c_str());
    page.init(pageName, packed.size() + 100, true, false);
    Util::RelAccX rax(page.mapped, false);
    rax.addField("dtsc_data", RAX_DTSC, packed.size());
    memcpy(rax.getPointer("dtsc_data"), packed.data(), packed.size());
    rax.setRCount(1);
    rax.setEndPos(1);
    rax.setReady();
  }

  /// Writes a trigger page of this type with one handler for these stream filters.
  void writeTrigger(const std::string & type, const JSON::Value & streams, IPC::sharedPage & page) {
    JSON::Value handlers;
    JSON::Value handler;
    handler["handler"] = "http://127.0.0.1:1/";
    handler["sync"] = false;
    handler["streams"] = streams;
    handlers.append(handler);
    char pageName[NAME_BUFFER_SIZE];
    snprintf(pageName, NAME_BUFFER_SIZE, SHM_TRIGGER, type.c_str());
    page.init(pageName, Triggers::pageSize(handlers), true, false);
    Triggers::writePage(page.mapped, page.len, type, handlers);
  }
} // namespace

int main() {
  const std::string suffix = std::to_string(getpid());
  const std::string unknown = "tagsunknown" + suffix;
  const std::string tagged = "tagsprivate" + suffix;
  const std::string untagged = "tagsnone" + suffix;
  IPC::sharedPage taggedPage, untaggedPage, positive, negative;
  writeStreamConfig(tagged, JSON::fromString("[\"private\"]"), taggedPage);
  writeStreamConfig(untagged, JSON::Value(), untaggedPage);
  const std::string positiveType = "TAGTEST_ONLY" + suffix;
  const std::string negativeType = "TAGTEST_NOT" + suffix;
  writeTrigger(positiveType, JSON::fromString("[\"#private\"]"), positive);
  writeTrigger(negativeType, JSON::fromString("[\"!#private\"]"), negative);
  if (!taggedPage || !untaggedPage || !positive || !negative) {
    fprintf(stderr, "FAIL: could not create the fixture pages\n");
    return 1;
  }

  // Tags that can be read decide as they always did.
  check(Triggers::shouldTrigger(positiveType, tagged), "a tag-filtered trigger does not fire for a stream with the tag");
  check(!Triggers::shouldTrigger(positiveType, untagged), "a tag-filtered trigger fires for a stream without the tag");
  check(!Triggers::shouldTrigger(negativeType, tagged), "a negated tag filter does not exclude a stream with the tag");
  check(Triggers::shouldTrigger(negativeType, untagged), "a negated tag filter excludes a stream without the tag");

  // Tags that cannot be read.
  check(Triggers::shouldTrigger(positiveType, unknown), "a tag-filtered trigger does not fire when the stream's tags cannot be read");
  check(Triggers::shouldTrigger(negativeType, unknown), "a negated tag filter excludes a stream whose tags cannot be read");

  std::set<std::string> tags;
  check(Util::streamTags(tagged, tags) && tags.count("private"), "the configured tag is not read");
  check(Util::streamTags(untagged, tags) && tags.empty(), "a stream without tags does not read as having none");
  check(!Util::streamTags(unknown, tags), "tags that cannot be read read as known");
  check(Util::streamMatches(tagged, "#private", false), "a tag match does not match a stream with the tag");
  check(!Util::streamMatches(unknown, "#private", false), "a tag limit matches a stream whose tags cannot be read");
  check(Util::streamMatches(unknown, "#private", true), "a tag filter that fires when unsure does not match");

  if (failures) {
    fprintf(stderr, "%d failure(s)\n", failures);
    return 1;
  }
  fprintf(stderr, "unknown stream tags fail closed: OK\n");
  return 0;
}
