// LD_PRELOAD helper: a resolver that cannot be reached right now, as on a machine whose DNS server
// does not answer. Every lookup of a name answers EAI_AGAIN and is appended to the file that
// MIST_TEST_RESOLVER_LOG names; numeric addresses resolve as usual.
#include <arpa/inet.h>
#include <cstdio>
#include <cstdlib>
#include <dlfcn.h>
#include <netdb.h>

extern "C" int getaddrinfo(const char *node, const char *service, const struct addrinfo *hints, struct addrinfo **res) {
  typedef int (*Resolver)(const char *, const char *, const struct addrinfo *, struct addrinfo **);
  static Resolver real = (Resolver)dlsym(RTLD_NEXT, "getaddrinfo");
  unsigned char binary[16];
  if (!node || inet_pton(AF_INET, node, binary) == 1 || inet_pton(AF_INET6, node, binary) == 1) {
    return real(node, service, hints, res);
  }
  if (const char *log = getenv("MIST_TEST_RESOLVER_LOG")) {
    if (FILE *f = fopen(log, "a")) {
      fprintf(f, "%s\n", node);
      fclose(f);
    }
  }
  return EAI_AGAIN;
}
