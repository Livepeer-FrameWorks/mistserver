#include <mist/jwt.h>
#include <mist/util.h>

#include <cassert>
#include <cstdio>
#include <string>
#include <unistd.h>

/// Checks that a token with a wrong HMAC is refused, and that the most detailed logs do not have
/// its signature or the correct one, which makes the refused token valid.
static bool refusesWithoutLoggingSignature(const std::string & token, const JWT::Key & key) {
  const std::string signature = token.substr(token.rfind('.') + 1);
  std::string wrong = token;
  char & first = wrong[wrong.size() - signature.size()];
  first = first == 'A' ? 'B' : 'A';

  FILE *log = tmpfile();
  if (!log) { return false; }
  fflush(stderr);
  const int savedStderr = dup(STDERR_FILENO);
  const auto savedLevel = Util::printDebugLevel;
  Util::printDebugLevel = 10;
  dup2(fileno(log), STDERR_FILENO);
  const bool accepted = JWT::JWS(wrong, 7, false).validateSignature(key);
  fflush(stderr);
  dup2(savedStderr, STDERR_FILENO);
  close(savedStderr);
  Util::printDebugLevel = savedLevel;

  std::string output;
  char buffer[4096];
  rewind(log);
  while (const size_t length = fread(buffer, 1, sizeof(buffer), log)) { output.append(buffer, length); }
  fclose(log);
  if (accepted) {
    fprintf(stderr, "A token with a wrong signature was accepted\n");
    return false;
  }
  if (output.find("Signature did not match HMAC") == std::string::npos) {
    fprintf(stderr, "The refusal was not logged\n");
    return false;
  }
  // The signatures only differ in their first character.
  if (output.find(signature.substr(1)) != std::string::npos) {
    fprintf(stderr, "The log of a refused token has a signature\n");
    return false;
  }
  return true;
}

int main(int argc, char **argv) {
  assert(argc > 2 && "Usage: jwttest <alg> <token> <key>(for alg!=none)");
  JWT::JWS jws(std::string(argv[2]), 7, false);

  // The implementation should understand 'none' for 'alg' and always reject it as valid signature
  if (std::string(argv[1]) == "none") {
    assert(!jws.validateSignature());
    return 0;
  }

  // When algorithm is not 'none' we need the key present in the args
  assert(argc > 3 && "Usage: jwttest <alg> <token> <key>");

  // Check whether the signature is valid using permissions to do anything for every stream
  const JWT::Key key = JWT::Key(JSON::fromString(std::string(argv[3])), "*", 7);
  assert(jws.validateSignature(key));
  if (argv[1][0] == 'H' && !refusesWithoutLoggingSignature(argv[2], key)) { return 1; }
  return 0;
}
