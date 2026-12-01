/// An HTTP connector that reports the requests it gets, for http_handover_integration.py.
#pragma once
#include "../src/output/output_http.h"

#include <mist/encode.h>
#include <mist/procs.h>

#include <stdlib.h>
#include <sys/stat.h>
#include <unistd.h>

namespace Mist {
  class OutHandoverProbe : public HTTPOutput {
    public:
      OutHandoverProbe(Socket::Connection & conn, Util::Config & cfg, JSON::Value & capa)
        : HTTPOutput(conn, cfg, capa) {}

      static void init(Util::Config *cfg, JSON::Value & capa) {
        HTTPOutput::init(cfg, capa);
        capa["name"] = "HandoverProbe";
        capa["friendly"] = "Handover probe";
        capa["desc"] = "Reports the requests it gets";
        capa["url_match"] = "/$.probe";
      }

      bool doesWebsockets() override { return true; }

      /// Takes the whole body before the request is answered.
      void preHTTP() override { H.headerOnly = false; }

      void onHTTP() override {
        const std::string answer = report(H);
        const bool headersOnly = (H.method == "HEAD");
        bodyData.truncate(0);
        H.Clean();
        H.SetHeader("Content-Length", (long long)answer.size());
        if (!headersOnly) { H.body = answer; }
        H.SendResponse("200", "OK", myConn);
        responded = true;
      }

      void preWebsocketConnect() override { upgrade = report(H); }
      void onWebsocketConnect() override { webSock->sendFrame(upgrade); }
      void onWebsocketFrame() override { webSock->sendFrame(webSock->data, webSock->data.size()); }

    private:
      std::string upgrade;

      /// Everything that the connector knows about a request, as JSON.
      std::string report(HTTP::Parser request) {
        JSON::Value r;
        r["pid"] = (int64_t)getpid();
        r["stream"] = streamName;
        request.body.assign(bodyData, bodyData.size());
        r["request"] = Encodings::Base64::encode(request.BuildRequest());
        // Open files without a name, other than standard input, output and errors.
        int64_t unnamed = 0;
        for (int fd = 3; fd < 1024; ++fd) {
          struct stat info;
          if (!fstat(fd, &info) && S_ISREG(info.st_mode) && !info.st_nlink) { ++unnamed; }
        }
        r["unnamed_files"] = unnamed;
        // A child process shows what this connector passes on to its own children.
        const char *python = getenv("HANDOVER_PROBE_PYTHON");
        if (python && !child) {
          int err = STDERR_FILENO;
          child = Util::Procs::StartPiped(std::deque<std::string>{python, "-c", "import time; time.sleep(120)"}, 0, 0, &err);
        }
        r["child"] = (int64_t)child;
        return r.toString();
      }

      pid_t child = 0;
  };
} // namespace Mist

typedef Mist::OutHandoverProbe mistOut;
