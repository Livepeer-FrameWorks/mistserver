#include "output_ebml.h"

#include <mist/shared_memory.h>
#include <mist/triggers.h>
#include <mist/util.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <sys/socket.h>
#include <unistd.h>

class DeniedPush : public Mist::OutEBML {
  public:
    unsigned failures = 0;
    DeniedPush(Socket::Connection & connection, Util::Config & config, JSON::Value & capability)
      : Mist::OutEBML(connection, config, capability) {
      H.method = "PUT";
      H.protocol = "HTTP/1.1";
      streamName = "sk_denied";
      reqUrl = "http://localhost/sk_denied%2Emkv?publish_token=secret";
    }
    void onFail(const std::string & reason, bool critical = false) override {
      ++failures;
      Mist::HTTPOutput::onFail(reason, critical);
    }
    /// Receives pushed bytes; returns whether the push goes on after them.
    bool receive(const std::string & bytes) {
      pushing = true;
      dataCallback(bytes.data(), bytes.size());
      return myConn && pushing;
    }
};

static std::string deniedPushTmp;

static void removeDeniedPushTmp() {
  rmdir((deniedPushTmp + "/mist").c_str());
  rmdir(deniedPushTmp.c_str());
}

int main(int argc, char **argv) {
  if (argc > 1 && std::string(argv[1]) == "PUSH_REWRITE") {
    char input[4096];
    while (read(STDIN_FILENO, input, sizeof(input)) > 0) {}
    return 0;
  }
  char directory[] = "/tmp/mist-denied-push-XXXXXX";
  if (!mkdtemp(directory)) { return 3; }
  // The pages of this run live in Mist's runtime directory under TMP until main's locals are
  // destroyed, so the directory is removed at exit, after them.
  deniedPushTmp = directory;
  atexit(removeDeniedPushTmp);
  setenv("TMP", directory, 1);
  setenv("UDP_API", "udp://127.0.0.1:0", 1);
  setenv("MIST_CONTROL", "1", 1);
  unsetenv("stream_raw");
  char name[NAME_BUFFER_SIZE];
  snprintf(name, sizeof(name), SHM_TRIGGER, "PUSH_REWRITE");
  unsigned failures = 0;
  std::string denialLog;
  {
    // The controller's page writer sizes the handler field to the handler, so the absolute path of
    // a build directory of any length reaches the trigger whole and the handler itself blanks the URL.
    JSON::Value handler;
    handler["handler"] = argv[0];
    handler["sync"] = true;
    handler["onfail"] = "deny";
    JSON::Value handlers;
    handlers.append(handler);
    IPC::sharedPage page(name, Triggers::pageSize(handlers), true, false);
    if (!page.mapped) { return 3; }
    Triggers::writePage(page.mapped, page.len, "PUSH_REWRITE", handlers);
    int pair[2];
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, pair)) { return 3; }
    {
      Socket::Connection connection(pair[0]);
      Util::Config config("ebml-denied-push");
      JSON::Value capability;
      Mist::OutEBML::init(&config, capability);
      config.getOption("streamname", true).append("sk_denied");
      DeniedPush output(connection, config, capability);
      FILE *captured = tmpfile();
      const int savedStderr = dup(STDERR_FILENO);
      if (!captured || savedStderr < 0) { return 3; }
      fflush(stderr);
      if (dup2(fileno(captured), STDERR_FILENO) < 0) { return 3; }
      output.preHTTP();
      fflush(stderr);
      if (dup2(savedStderr, STDERR_FILENO) < 0) { return 3; }
      close(savedStderr);
      rewind(captured);
      char buffer[4096];
      size_t count;
      while ((count = fread(buffer, 1, sizeof(buffer), captured))) { denialLog.append(buffer, count); }
      fclose(captured);
      failures = output.failures;
    }
    close(pair[1]);
  }
  // A pushed element larger than the read buffer can hold ends the push; a smaller one is waited for.
  const std::string sizes[] = {std::string("\xA3\x01\x00\x00\x00\x40\x00\x00\x00", 9), // SimpleBlock of 1 GiB
                               std::string("\xA3\x01\x00\x00\x01\x40\x00\x00\x00", 9)}; // SimpleBlock of 5 GiB
  for (size_t i = 0; i < 2; ++i) {
    int pair[2];
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, pair)) { return 3; }
    {
      Socket::Connection connection(pair[0]);
      Util::Config config("ebml-oversized-push");
      JSON::Value capability;
      Mist::OutEBML::init(&config, capability);
      DeniedPush output(connection, config, capability);
      if (output.receive(sizes[i]) != !i) {
        fprintf(stderr, "A push with an element of %s\n", i ? "5 GiB was kept open" : "1 GiB was ended");
        return 1;
      }
    }
    close(pair[1]);
  }
  Util::ResizeablePointer buffer;
  if (buffer.allocate(0x100000001ull)) {
    fprintf(stderr, "A buffer claims to have room for more bytes than it can hold\n");
    return 1;
  }
  if (failures != 1) {
    fprintf(stderr, "Denied MKV push continued into source admission: %u failures, expected one\n", failures);
    return 1;
  }
  if (denialLog.find("blanked") == std::string::npos) {
    fprintf(stderr, "Denied MKV push did not record its refusal: %s\n", denialLog.c_str());
    return 1;
  }
  if (denialLog.find("sk_denied") != std::string::npos || denialLog.find("publish_token=secret") != std::string::npos) {
    fprintf(stderr, "Denied MKV push leaked publishing credentials: %s\n", denialLog.c_str());
    return 1;
  }
  return 0;
}
