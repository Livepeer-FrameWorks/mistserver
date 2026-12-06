#include <mist/config.h>

#include <getopt.h>
#include <iostream>

/// An option that takes a number, like MistOutDTSC's --syncmode, reads as false when that number
/// is 0, whether it was given on the command line or left at its default.
int main() {
  int failures = 0;
  for (const char *given : {"0", "1", "7", ""}) {
    Util::Config conf("configintegerbool");
    JSON::Value option;
    option["arg"] = "integer";
    option["long"] = "syncmode";
    option["short"] = "x";
    option["default"] = 0;
    option["help"] = "0 for async, 1 for sync";
    conf.addOption("syncmode", option);
    char name[] = "configintegerbool";
    char flag[] = "--syncmode";
    char value[8];
    snprintf(value, sizeof(value), "%s", given);
    char *args[] = {name, flag, value, 0};
    char **argv = args;
    int argc = *given ? 3 : 1;
    optind = 1;
    if (!conf.parseArgs(argc, argv)) {
      std::cerr << "FAIL: parsing --syncmode " << given << std::endl;
      return 1;
    }
    const bool expected = *given && atoi(given) != 0;
    if (conf.getBool("syncmode") != expected) {
      std::cerr << "FAIL: --syncmode " << (*given ? given : "(not given)") << " reads as "
                << (expected ? "false" : "true") << std::endl;
      ++failures;
    }
  }
  if (failures) { return 1; }
  std::cout << "integer options read as false at 0" << std::endl;
  return 0;
}
