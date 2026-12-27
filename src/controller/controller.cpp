#include "controller_api.h"
#include "controller_capabilities.h"
#include "controller_connectors.h"
#include "controller_discovery.h"
#include "controller_external_writers.h"
#include "controller_log_thread.h"
#include "controller_push.h"
#include "controller_statistics.h"
#include "controller_storage.h"
#include "controller_streams.h"
#include "controller_updater.h"
#include "controller_uplink.h"
#include "controller_variables.h"

#include <mist/auth.h>
#include <mist/config.h>
#include <mist/defines.h>
#include <mist/ev.h>
#include <mist/http_parser.h>
#include <mist/procs.h>
#include <mist/shared_memory.h>
#include <mist/socket.h>
#include <mist/stream.h>
#include <mist/timing.h>
#include <mist/triggers.h>
#include <mist/util.h>

#include <cstring>
#include <ctime>
#include <iostream>
#include <mutex>
#include <signal.h>
#include <sstream>
#include <stdio.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <thread>

/// Whether host names only loopback addresses of this host. An empty host means all interfaces.
static bool loopbackOnly(const std::string & host) {
  if (!host.size()) { return false; }
  const std::deque<Socket::Address> addrs = Socket::getAddrs(host, 0);
  if (!addrs.size()) { return false; }
  for (const Socket::Address & addr : addrs) {
    const sockaddr *sa = addr;
    if (sa->sa_family == AF_INET) {
      if (((const uint8_t *)&((const sockaddr_in *)sa)->sin_addr)[0] != 127) { return false; }
      continue;
    }
    if (sa->sa_family != AF_INET6) { return false; }
    const in6_addr & ip6 = ((const sockaddr_in6 *)sa)->sin6_addr;
    if (IN6_IS_ADDR_LOOPBACK(&ip6)) { continue; }
    if (!IN6_IS_ADDR_V4MAPPED(&ip6) || ip6.s6_addr[12] != 127) { return false; }
  }
  return true;
}

#ifndef COMPILED_USERNAME
#define COMPILED_USERNAME ""
#define COMPILED_PASSWORD ""
#endif

#ifdef SSL
class crtAndKey {
  public:
    crtAndKey() {
      mbedtls_x509_crt_init(&crt);
      mbedtls_pk_init(&key);
    }
    mbedtls_x509_crt crt;
    mbedtls_pk_context key;
    std::string crtFile, keyFile;
};
std::deque<crtAndKey> srvcerts;

static int cert_callback(void *p_info, mbedtls_ssl_context *ssl, const unsigned char *name, size_t name_len) {
  std::string sniName((char *)name, name_len);

  for (auto & it : srvcerts) {
    std::string subject((char *)it.crt.subject.val.p, it.crt.subject.val.len);
    if (sniName != subject) {
      bool found = false;
      mbedtls_asn1_sequence *cur = &it.crt.subject_alt_names;
      while (cur) {
        if (sniName == std::string((char *)cur->buf.p, cur->buf.len)) {
          found = true;
          break;
        }
        if (cur->buf.len && cur->buf.p[0] == '*' && sniName.size() >= cur->buf.len) {
          if (sniName.substr(sniName.size() - (cur->buf.len - 1)) == std::string((char *)cur->buf.p + 1, cur->buf.len - 1)) {
            if (sniName.substr(0, sniName.size() - (cur->buf.len - 1)).find('.') == std::string::npos) {
              found = true;
              break;
            }
          }
        }
        cur = cur->next;
      }
      if (!found) { continue; }
    }
    MEDIUM_MSG("Matched %s to (%s, %s)!", sniName.c_str(), it.crtFile.c_str(), it.keyFile.c_str());

    int r = mbedtls_ssl_set_hs_own_cert(ssl, &(it.crt), &(it.key));
    if (r) { WARN_MSG("Could not set certificate!"); }
    return r;
  }
  WARN_MSG("Could not find matching certificate for %s; using default certificate instead", sniName.c_str());
  int r = mbedtls_ssl_set_hs_own_cert(ssl, &(srvcerts.begin()->crt), &(srvcerts.begin()->key));
  if (r) { WARN_MSG("Could not set certificate!"); }
  return r;
}
#endif

uint64_t lastConfRead = 0;

/// the following function is a simple check if the user wants to proceed to fix (y), ignore (n) or
/// abort on (a) a question
static inline char yna(std::string &user_input){
  if (!user_input.size()){return 'x';}
  switch (user_input[0]){
  case 'y':
  case 'Y': return 'y'; break;
  case 'n':
  case 'N': return 'n'; break;
  case 'a':
  case 'A': return 'a'; break;
  case 't':
  case 'T': return 't'; break;
  default: return 'x'; break;
  }
}

/// createAccount accepts a string in the form of username:account
/// and creates an account.
void createAccount(std::string account){
  if (account.size() > 0){
    size_t colon = account.find(':');
    if (colon != std::string::npos && colon != 0 && colon != account.size()){
      std::string uname = account.substr(0, colon);
      std::string pword = account.substr(colon + 1, std::string::npos);
      Controller::Storage["account"][uname]["password"] = Secure::md5(pword);
    }
  }
}

/// API account taken from MIST_API_USERNAME / MIST_API_PASSWORD when the controller starts.
/// Only the controller process holds it; see takeEnvAccount.
static std::string envAccountUser;
static std::string envAccountPass;

/// Removes an environment variable and overwrites its value in place, so neither processes
/// spawned afterwards nor /proc/<pid>/environ of this process can read it. Returns the value.
static std::string takeEnvVar(const char *name) {
  char *val = getenv(name);
  if (!val) { return ""; }
  std::string ret(val);
  memset(val, 0, ret.size());
  unsetenv(name);
  return ret;
}

/// Takes the API account from MIST_API_PASSWORD and MIST_API_USERNAME (default "frameworks")
/// and removes both from the environment. It runs before this process spawns anything, so
/// no input, output or other child ever inherits the password.
static void takeEnvAccount() {
  std::string user = takeEnvVar("MIST_API_USERNAME");
  std::string pass = takeEnvVar("MIST_API_PASSWORD");
  size_t first = user.find_first_not_of(" \t\r\n");
  size_t last = user.find_last_not_of(" \t\r\n");
  user = (first == std::string::npos) ? "" : user.substr(first, last - first + 1);
  if (pass.empty()) { return; }
  envAccountUser = user.size() ? user : "frameworks";
  envAccountPass = pass;
}

/// Exports the taken API account again for exactly one controller (re)start by the angel process.
static void exportEnvAccount() {
  if (envAccountPass.empty()) { return; }
  setenv("MIST_API_USERNAME", envAccountUser.c_str(), 1);
  setenv("MIST_API_PASSWORD", envAccountPass.c_str(), 1);
}

/// Removes the account exported by exportEnvAccount from the environment again.
static void unexportEnvAccount() {
  if (envAccountPass.empty()) { return; }
  takeEnvVar("MIST_API_USERNAME");
  takeEnvVar("MIST_API_PASSWORD");
}

/// Stores the environment API account like `-a user:password` does. An account given with
/// -a takes precedence, and then the environment account is not applied.
static void createEnvAccount() {
  if (envAccountPass.empty()) { return; }
  if (Controller::conf.getString("account").size()) {
    WARN_MSG("Ignoring MIST_API_USERNAME/MIST_API_PASSWORD: an account was given with -a");
    return;
  }
  if (envAccountUser.find(':') != std::string::npos) {
    FAIL_MSG("Ignoring MIST_API_USERNAME/MIST_API_PASSWORD: the username may not contain ':'");
    return;
  }
  Controller::Storage["account"][envAccountUser]["password"] = Secure::md5(envAccountPass);
  INFO_MSG("API account '%s' set from MIST_API_USERNAME/MIST_API_PASSWORD", envAccountUser.c_str());
}

/// Bitmask:
/// 1 = Auto-read config from disk
/// 2 = Auto-write config to disk
static int configrw;

/// Status monitoring runner.
/// Checks status of "protocols" (listening outputs)
/// Updates config from disk when changed
/// Writes config to disk after some time of no changes
size_t statusMonitor() {
  // Check configuration file last changed time
  uint64_t confTime = Util::getFileUnixTime(Controller::conf.getString("configFile"));
  if (Controller::Storage.isMember("config_split")) {
    jsonForEach (Controller::Storage["config_split"], cs) {
      if (cs->isString()) {
        uint64_t subTime = Util::getFileUnixTime(cs->asStringRef());
        if (subTime && subTime > confTime) { confTime = subTime; }
      }
    }
  }
  // If we recently wrote, assume we know the contents since that time, too.
  if (lastConfRead < Controller::lastConfigWrite) { lastConfRead = Controller::lastConfigWrite; }
  // If the config has changed, update Controller::lastConfigChange
  {
    JSON::Value currConfig;
    Controller::getConfigAsWritten(currConfig);
    if (Controller::lastConfigSeen != currConfig) {
      Controller::lastConfigChange = Util::epoch();
      Controller::lastConfigSeen = currConfig;
    }
  }
  if (configrw & 1) {
    // Read from disk if they are newer than our last read
    if (confTime && confTime > lastConfRead) {
      INFO_MSG("Configuration files changed - reloading configuration from disk");
      std::lock_guard<std::mutex> guard(Controller::configMutex);
      Controller::readConfigFromDisk();
      lastConfRead = Controller::lastConfigChange;
    }
  }
  if (configrw & 2) {
    // Write to disk if we have made no changes in the last 60 seconds and the files are older than the last change
    if (Controller::lastConfigChange > Controller::lastConfigWrite && Controller::lastConfigChange < Util::epoch() - 60) {
      std::lock_guard<std::mutex> guard(Controller::configMutex);
      Controller::writeConfigToDisk();
      if (lastConfRead < Controller::lastConfigWrite) { lastConfRead = Controller::lastConfigWrite; }
    }
  }

  // checks online protocols, reports changes to status
  if (Controller::CheckProtocols(Controller::Storage["config"]["protocols"], Controller::capabilities)) {
    Controller::writeProtocols();
  }
  // checks stream status
  jsonForEach (Controller::Storage["streams"], jit) { Controller::checkStream(jit.key(), *jit); }
  return 3000;
}

void handleUSR1(int signum, siginfo_t *sigInfo, void *ignore){
  LOG_MSG("CONF", "USR1 received - restarting controller");
  Util::logExitReason(ER_CLEAN_RESTART, "USR1 received - restarting");
  Util::Config::is_restarting = true;
  raise(SIGINT); // trigger restart
}

void handleUSR1Parent(int signum, siginfo_t *sigInfo, void *ignore){
  LOG_MSG("CONF", "USR1 received - passing on to child");
  Util::Config::is_restarting = true;
}

static inline bool missingAccountConfig(){
  return !Controller::Storage.isMember("account") || Controller::Storage["account"].size() < 1;
}

static inline bool missingProtocolConfig(){
  return (Controller::capabilities["connectors"].size()) &&
         (!Controller::Storage.isMember("config") || !Controller::Storage["config"].isMember("protocols") ||
          Controller::Storage["config"]["protocols"].size() < 1);
}

static std::string getWebSetupUrl(const Socket::Server &apiSock){
  HTTP::URL url("http://localhost:4242");
  Socket::Address boundAddr = apiSock.getBoundAddr();
  url.host = boundAddr.host();
  if (url.host == "::"){url.host = "[::1]";}
  if (url.host == "0.0.0.0"){url.host = "127.0.0.1";}
  if (!url.host.size()){url.host = "127.0.0.1";}
  url.setPort(boundAddr.port());
  if (!boundAddr.port()){
    uint64_t cfgPort = Controller::conf.getInteger("port");
    if (cfgPort){url.setPort(cfgPort);}
  }
  return url.getUrl();
}

static bool readConsoleLine(std::string &lineOut){
  lineOut.clear();
  int ttyIn = open("/dev/tty", O_RDONLY);
  if (ttyIn < 0){return false;}
  char c = 0;
  while (read(ttyIn, &c, 1) == 1){
    if (c == '\n'){
      close(ttyIn);
      return true;
    }
    if (c != '\r'){lineOut += c;}
  }
  close(ttyIn);
  return lineOut.size();
}

static bool askConsoleValue(const std::string &question, std::string &outVal){
  while (Controller::conf.is_active){
    std::cout << std::endl << question << std::endl << "> ";
    std::cout.flush();
    if (!readConsoleLine(outVal)){return false;}
    if (outVal.size()){return true;}
    std::cout << "Please provide a value." << std::endl;
  }
  return false;
}

static void enableDefaultProtocols(){
  jsonForEach(Controller::capabilities["connectors"], it){
    if (it->isMember("PUSHONLY")){continue;}
    if (it->isMember("NODEFAULT")){continue;}
    if (!it->isMember("required")){
      JSON::Value newProtocol;
      newProtocol["connector"] = it.key();
      Controller::Storage["config"]["protocols"].append(newProtocol);
    }
  }
}

bool interactiveFirstTimeSetup(const std::string &setupUrl){
  std::cout << std::endl
            << "Initial setup is available through the web interface at " << setupUrl
            << " or through this console."
            << std::endl;

  // check for username
  if (missingAccountConfig()){
    while (Controller::conf.is_active && missingAccountConfig()){
      std::string inString;
      std::cout << std::endl << "Create an account now? (y)es, (n)o, (a)bort: ";
      std::cout.flush();
      if (!readConsoleLine(inString)){return true;}
      switch (yna(inString)){
      case 'y': {
        std::string userInput;
        std::string passInput;
        if (!askConsoleValue("Please input your desired username:", userInput)){return true;}
        if (!askConsoleValue("Please input your desired password:", passInput)){return true;}
        createAccount(userInput + ":" + passInput);
      } break;
      case 'n': break;
      case 'a': return false; // abort bootup
      case 't': {
        createAccount("test:test");
        if (missingProtocolConfig()) {
          // for local testing: mimic legacy hidden test path behavior
          jsonForEach(Controller::capabilities["connectors"], it){
            if (it->isMember("PUSHONLY")){continue;}
            if (it->isMember("NODEFAULT")){continue;}
            if (!it->isMember("required")){
              JSON::Value newProtocol;
              newProtocol["connector"] = it.key();
              newProtocol["debug"] = 4;
              Controller::Storage["config"]["protocols"].append(newProtocol);
            }
          }
        }
        Controller::Storage["streams"]["live"]["source"] = "push://";
      } break;
      default: std::cout << "Please respond with y, n or a." << std::endl; break;
      }
    }
  }

  // check for protocols
  if (missingProtocolConfig()){
    while (Controller::conf.is_active && missingProtocolConfig()){
      std::string inString;
      std::cout << std::endl
                << "Do you want to enable all default protocols now, or configure them later via the API or web "
                   "interface? (e)nable, (s)kip, (a)bort: ";
      std::cout.flush();
      if (!readConsoleLine(inString)){return true;}
      char choice = inString.size() ? tolower(inString[0]) : 'x';
      if (choice == 'e'){
        enableDefaultProtocols();
      }else if (choice == 's'){
        break;
      }else if (choice == 'a'){
        return false;
      }else{
        std::cout << "Please respond with e, s or a." << std::endl;
      }
    }
  }
  return true;
}

///\brief The main loop for the controller.
int main_loop(int argc, char **argv){
  {
    struct sigaction new_action;
    new_action.sa_sigaction = handleUSR1;
    sigemptyset(&new_action.sa_mask);
    new_action.sa_flags = 0;
    sigaction(SIGUSR1, &new_action, NULL);
  }
  Controller::isTerminal = Controller::isColorized = isatty(fileno(stdout));
  if (!isatty(fileno(stdin))){Controller::isTerminal = false;}
  Controller::Storage = JSON::fromFile("config.json");

  JSON::Value stored_port(PARSEJSON, R"-({"long":"port", "short":"p", "arg":"integer", "help":"TCP port to listen on."})-");
  stored_port["default"] = Controller::Storage["config"]["controller"]["port"];
  if (!stored_port["default"]){stored_port["default"] = 4242;}
  Controller::conf.addOption("port", stored_port);

  JSON::Value stored_interface(PARSEJSON, R"-({
    "long":"interface",
    "short":"i",
    "arg":"string",
    "help":"Interface address to listen on, or 0.0.0.0 for all available interfaces."
  })-");
  stored_interface["default"] = Controller::Storage["config"]["controller"]["interface"];
  if (!stored_interface["default"]){stored_interface["default"] = "0.0.0.0";}
  Controller::conf.addOption("interface", stored_interface);

  JSON::Value stored_user(PARSEJSON, R"-({
    "long":"username",
    "short":"u",
    "arg":"string",
    "help":"Username to transfer privileges to, default is root."
  })-");
  stored_user["default"] = Controller::Storage["config"]["controller"]["username"];
  if (!stored_user["default"]) { stored_user["default"] = "root"; }
  Controller::conf.addOption("username", stored_user);

  JSON::Value stored_cert(PARSEJSON, R"-({
    "long":"certificate",
    "short":"x",
    "arg":"string",
    "help":"Path to certificate .pem file for TLS (HTTPS)"
  })-");
  stored_cert["default"] = Controller::Storage["config"]["controller"]["certificate"];
  Controller::conf.addOption("certificate", stored_cert);

  JSON::Value stored_key(PARSEJSON, R"-({
    "long":"key",
    "short":"X",
    "arg":"string",
    "help":"Path to key .pem file for TLS (HTTPS)"
  })-");
  stored_key["default"] = Controller::Storage["config"]["controller"]["key"];
  Controller::conf.addOption("key", stored_key);

  Controller::conf.addOption("account", R"-({
    "long":"account",
    "short":"a",
    "arg":"string",
    "default":"",
    "help":"A username:password string to create a new account with. Without it, the MIST_API_PASSWORD and MIST_API_USERNAME (default: frameworks) environment variables set the account; the controller removes both from its environment before starting anything."
  })-");
  Controller::conf.addOption("logfile", R"-({
    "long":"logfile",
    "short":"L",
    "arg":"string"
    "default":"",
    "help":"Redirect all standard output to a " "log file, provided with an argument."
  })-");
  Controller::conf.addOption("accesslog", R"-({
    "long":"accesslog",
    "short":"A",
    "arg":"string",
    "default":"LOG",
    "help":"Where to write the access log. If set to 'LOG' (the default), writes to wherever the log is written to. If empty, access logging is turned off. Otherwise, writes to the given filename."
  })-");
  Controller::conf.addOption("configFile", R"-({
    "long":"config",
    "short":"c",
    "arg":"string",
    "default":"config.json",
    "help":"Specify a config file other than default."
  })-");

  Controller::conf.addOption("configrw", R"-({
    "long":"configrw",
    "short":"C",
    "arg":"string",
    "default":"rw",
    "help":"If 'r', read config changes from disk. If 'w', writes them to disk after 60 seconds of no changes. If 'rw', does both (default). In all other cases does neither."
  })-");
#ifdef UPDATER
  Controller::conf.addOption("update", R"-({
    "long":"update",
    "short":"D",
    "default":0,
    "help":"Check for and install updates before starting."
  })-");
#endif
  Controller::conf.addOption("prometheus", R"-({
    "long":"prometheus",
    "short":"S",
    "arg":"string"
    "default":"metrics",
    "help":"Subpath for Prometheus-style stats over the API port. Set to empty string to disable."
  })-");
  Controller::conf.parseArgs(argc, argv);
  if (Controller::conf.getString("logfile") != ""){
    // open logfile, dup stdout to logfile
    int output = open(Controller::conf.getString("logfile").c_str(), O_APPEND | O_CREAT | O_WRONLY, S_IRWXU);
    if (output < 0){
      DEBUG_MSG(DLVL_ERROR, "Could not redirect output to %s: %s",
                Controller::conf.getString("logfile").c_str(), strerror(errno));
      return 7;
    }else{
      Controller::isTerminal = Controller::isColorized = false;
      dup2(output, STDOUT_FILENO);
      dup2(output, STDERR_FILENO);
      time_t rawtime;
      struct tm *timeinfo;
      struct tm tmptime;
      char buffer[25];
      time(&rawtime);
      timeinfo = localtime_r(&rawtime, &tmptime);
      strftime(buffer, 25, "%c", timeinfo);
      std::cerr << std::endl
                << std::endl
                << "!----" APPNAME " Started at " << buffer << " ----!" << std::endl;
    }
  }
  
  // We need to do this before we start the log reader, since the log reader might parse messages
  // from pushes, which block if this list is not read yet.
  Controller::initPushCheck();

  int logInput = -1;
  { // spawn thread that reads stderr of process
    std::string logPipe = Util::getTmpFolder() + "MstLog";
    if (mkfifo(logPipe.c_str(), S_IWUSR | S_IRUSR | S_IRGRP | S_IROTH) != 0) {
      if (errno != EEXIST) { ERROR_MSG("Could not create log message pipe %s: %s", logPipe.c_str(), strerror(errno)); }
    }
    if ((logInput = open(logPipe.c_str(), O_RDONLY | O_NONBLOCK)) == -1) {
      ERROR_MSG("Could not open log message pipe %s: %s; falling back to unnamed pipe", logPipe.c_str(), strerror(errno));
      int pipeErr[2];
      if (!pipe(pipeErr)) {
        dup2(pipeErr[1], STDERR_FILENO); // cause stderr to write to the pipe
        close(pipeErr[1]); // close the unneeded pipe file descriptor
        logInput = pipeErr[0];
      }
    } else {
      // Set the read end to blocking mode
      int inFDflags = fcntl(logInput, F_GETFL, 0);
      fcntl(logInput, F_SETFL, inFDflags & (~O_NONBLOCK));

      // Attempt to open and redirect log messages to named pipe
      int outFD = -1;
      if ((outFD = open(logPipe.c_str(), O_WRONLY)) == -1) {
        ERROR_MSG("Can't write to log pipe %s: %s; falling back to standard error", logPipe.c_str(), strerror(errno));
      } else {
        dup2(outFD, STDERR_FILENO); // cause stderr to write to the pipe
        close(outFD); // close the unneeded pipe file descriptor
      }
    }
  }
  if (logInput == -1) {
    FAIL_MSG("Could nog start logger; aborting run!");
    return 3;
  }
  // Start reading log messages
  Util::Procs::socketList.insert(logInput); // Mark this FD as needing to be closed before forking
  Controller::logReaderStop = false;
  Controller::LogThread logThread(std::thread(Controller::handleMsg, logInput), logInput, STDERR_FILENO, &Controller::logReaderStop);
  setenv("MIST_CONTROL", "1", 0); // Signal in the environment that the controller handles all children

#ifdef __CYGWIN__
  // Wipe shared memory, unless NO_WIPE_SHM is set
  if (!getenv("NO_WIPE_SHM")){
    Util::Config::wipeShm();
    setenv("NO_WIPE_SHM", "1", 1);
  }
#endif

  Controller::E.setup();

  Controller::readConfigFromDisk();
  Controller::writeConfig();
  if (!Controller::conf.is_active) { return 0; }
  Controller::checkAvailProtocols();
  Controller::checkAvailTriggers();
  Controller::writeCapabilities();
  Controller::updateBandwidthConfig();
  createAccount(Controller::conf.getString("account"));
  createEnvAccount();
  Controller::conf.setMutexAborter(&Controller::configMutex);
  
  // Check initial load stats
  Controller::updateLoad();
  // Warn if we're running with very little resources available
  Controller::checkSpecs();

  // Generate instanceId once per boot.
  if (Controller::instanceId == ""){
    do{
      uint32_t ranNum;
      Util::getRandomBytes(&ranNum, 4);
      Controller::instanceId += (char)(64 + ranNum % 62);
    }while (Controller::instanceId.size() < 16);
  }

  // Set configrw to correct value
  {
    configrw = 0;
    if (Controller::conf.getString("configrw") == "r"){
      configrw = 1;
    }else if (Controller::conf.getString("configrw") == "w"){
      configrw = 2;
    }else if (Controller::conf.getString("configrw") == "rw"){
      configrw = 3;
    }
  }

  // Listen on API port
  Socket::Server apiSock;
  if (!Controller::conf.setupServerSocket(apiSock)) {
    Util::logExitReason(ER_READ_START_FAILURE, "Could not listen on API port - aborting");
    return 0;
  }
  const std::string setupUrl = getWebSetupUrl(apiSock);

  if (Controller::isTerminal && (missingAccountConfig() || missingProtocolConfig())) {
    if (!interactiveFirstTimeSetup(setupUrl)) { return 0; }
  } else if (missingAccountConfig() || missingProtocolConfig()) {
    LOG_MSG("CONF", "Initial setup is available through the web interface at %s", setupUrl.c_str());
  }

  // Check if we have a usable server, if not, print messages with helpful hints
  {
    std::string msg;
    // check for username
    if (missingAccountConfig()) {
      msg += "No login configured. ";
    }
    // check for protocols
    if (missingProtocolConfig()) {
      msg += "No protocols enabled. ";
    }
    // check for streams - regardless of logfile setting
    if (!Controller::Storage.isMember("streams") || Controller::Storage["streams"].size() < 1) {
      msg += "No streams configured. ";
    }
    if (msg.size()) {
      msg += "This can be configured through the web interface at " + setupUrl + " or through the API";
      LOG_MSG("CONF", "%s", msg.c_str());
    }
  }

  Controller::initStats();
  Controller::initStorage();
  Controller::initDiscovery();
  Controller::loadActiveConnectors();
  Controller::externalWritersToShm();

#ifdef SSL
  Controller::isTLSEnabled = false;
  mbedtls_entropy_context entropy;
  mbedtls_ctr_drbg_context ctr_drbg;
  mbedtls_ssl_config sslConf;
  mbedtls_x509_crt srvcert;
  mbedtls_pk_context pkey;
  // No cert or key? Non-SSL mode.
  if (!Controller::conf.getString("certificate").size() || !Controller::conf.getString("key").size()) {
    INFO_MSG("No cert or key set, regular HTTP mode");
  } else {

    INFO_MSG("Cert and key set, HTTPS mode");

    // Declare and set up all required mbedtls structures
    int ret;
    mbedtls_ssl_config_init(&sslConf);
    mbedtls_entropy_init(&entropy);
    mbedtls_pk_init(&pkey);
    mbedtls_x509_crt_init(&srvcert);
    mbedtls_ctr_drbg_init(&ctr_drbg);
    Controller::isTLSEnabled = true;

    mbedtls_debug_set_threshold(3);
    mbedtls_ssl_conf_dbg(&sslConf, [](void *ctx, int level, const char *file, int line, const char *str) {
      const int lvl = level + 5;
      if (Util::printDebugLevel >= lvl) {
        fprintf(stderr, "%.8s|%.30s|%d|%.100s:%d|%.200s|TLS: %s\n", DBG_LVL_LIST[lvl], MIST_PROG, getpid(), file, line,
                Util::streamName, str);
      }
    }, 0);

    // seed the rng
    if ((ret = mbedtls_ctr_drbg_seed(&ctr_drbg, mbedtls_entropy_func, &entropy, (const unsigned char *)APPNAME, strlen(APPNAME))) != 0) {
      FAIL_MSG("Could not seed the random number generator!");
    }

    // Read certificate chain(s) from cmdline option(s)
    bool ignoreKeys = false;
    JSON::Value certs = Controller::conf.getOption("certificate", true);
    jsonForEach (certs, it) {
      const std::string & cFile = it->asStringRef();
      if (!cFile.size()) { continue; } // Ignore empty entries (default is empty)
      srvcerts.push_back(crtAndKey());
      crtAndKey & srvcert = srvcerts.back();
      if (cFile[0] == '[') {
        ignoreKeys = true;
        JSON::Value crtCnf(PARSEJSON, cFile);
        jsonForEachConst (crtCnf, jt) {
          if (!jt->asStringRef().size()) { continue; }
          if (jt.num() + 1 != crtCnf.size()) {
            if (!srvcert.crtFile.size()) { srvcert.crtFile = jt->asStringRef(); }
            ret = mbedtls_x509_crt_parse_file(&srvcert.crt, jt->asStringRef().c_str());
            if (ret) { WARN_MSG("Could not load any certificates from file: %s", jt->asStringRef().c_str()); }
          } else {
            srvcert.keyFile = jt->asStringRef();
            ret = mbedtls_pk_parse_keyfile(&(srvcert.key), jt->asStringRef().c_str(), NULL
#if MBEDTLS_VERSION_MAJOR > 2
                                           ,
                                           mbedtls_ctr_drbg_random, &ctr_drbg
#endif
            );
            if (ret) { WARN_MSG("Could not load any keys from file: %s", jt->asStringRef().c_str()); }
          }
        }
        continue;
      }
      srvcert.crtFile = cFile;
      ret = mbedtls_x509_crt_parse_file(&srvcert.crt, cFile.c_str());
      if (ret != 0) { WARN_MSG("Could not load any certificates from file: %s", cFile.c_str()); }
    }

    if (!ignoreKeys) {
      auto crtIt = srvcerts.begin();
      // Read key from cmdline option
      JSON::Value keys = Controller::conf.getOption("key", true);
      jsonForEach (keys, it) {
        if (!it->asStringRef().size()) { continue; } // Ignore empty entries (default is empty)
        if (crtIt == srvcerts.end()) { break; }
        crtIt->keyFile = it->asStringRef();
        ret = mbedtls_pk_parse_keyfile(&(crtIt->key), it->asStringRef().c_str(), NULL
#if MBEDTLS_VERSION_MAJOR > 2
                                       ,
                                       mbedtls_ctr_drbg_random, &ctr_drbg
#endif
        );
        if (ret != 0) { WARN_MSG("Could not load any keys from file: %s", Controller::conf.getString("key").c_str()); }
        ++crtIt;
      }
    }

    if ((ret = mbedtls_ssl_config_defaults(&sslConf, MBEDTLS_SSL_IS_SERVER, MBEDTLS_SSL_TRANSPORT_STREAM,
                                           MBEDTLS_SSL_PRESET_DEFAULT)) != 0) {
      FAIL_MSG("SSL config defaults failed");
      return false;
    }
    mbedtls_ssl_conf_rng(&sslConf, mbedtls_ctr_drbg_random, &ctr_drbg);
    mbedtls_ssl_conf_ca_chain(&sslConf, srvcert.next, NULL);
    if ((ret = mbedtls_ssl_conf_own_cert(&sslConf, &srvcert, &pkey)) != 0) {
      FAIL_MSG("SSL config own certificate failed");
      return false;
    }
    mbedtls_ssl_conf_sni(&sslConf, cert_callback, (void *)&srvcerts);
  }
#endif

  // Handle expiring admin_http tokens
  Controller::E.addInterval([&]() {
    if (!Controller::Storage.isMember("admin_http")) { return (size_t)60000; }
    std::deque<std::string> toDelete;
    uint64_t now = Util::epoch();
    size_t nextCheck = 60000;
    JSON::Value & admHttp = Controller::Storage["admin_http"];
    jsonForEachConst (admHttp, it) {
      if ((*it)["expire"].asInt() <= now) {
        toDelete.push_back(it.key());
      } else {
        uint64_t timeLeft = ((*it)["expire"].asInt() - now) * 1000;
        if (timeLeft < nextCheck) { nextCheck = timeLeft; }
      }
    }
    for (const std::string & it : toDelete) { admHttp.removeMember(it); }
    return nextCheck;
  }, 1000);

  Controller::E.addInterval(Controller::jwkUriCheck, 1000);
  Controller::E.addInterval(Controller::runStats, 1000);
  Controller::E.addInterval(Controller::updateLoad, 1000);
  Controller::E.addInterval(Controller::handleStreamMeta, 1000);
  Controller::variableTimer = Controller::E.addInterval(Controller::variableRun, 750);
  Controller::discoveryTimer = Controller::E.addInterval(Controller::discoveryRun, 10000);
  Controller::E.addInterval(Controller::runPushCheck, 1000);
  Controller::E.addInterval(statusMonitor, 3000);
  Controller::E.addSocket(apiSock.getSocket(), [&](void *) {
    APIConn *aConn = new APIConn(Controller::E, apiSock, [&](Socket::Connection & C) {
#ifdef SSL
      if (Controller::isTLSEnabled && !C.sslAccept(&sslConf, &ctr_drbg)) { return false; }
#endif
      return true;
    });
    if (!aConn) {
      FAIL_MSG("Could not create new API connection: out of memory");
      return;
    }
    // Delete the APIConn object if the connection failed
    if (!aConn->C) { delete aConn; }
  }, 0);

  Controller::writeUDPTokens();
  // Set up UDP API socket
  Socket::UDPConnection uSock(true);
  Util::Procs::socketList.insert(uSock.getSock());
  uint16_t boundPort = 0;
  bool warned = false;
  auto attemptBind = [&]() {
    Util::Procs::socketList.erase(uSock.getSock());
    HTTP::URL udpApiAddr("udp://localhost:4242");
    if (getenv("UDP_API")) { udpApiAddr = HTTP::URL(getenv("UDP_API")); }
    // The UDP API is for programs on this host. Only an operator who trusts local clients may open it
    // on an address that other hosts can reach.
    if (!loopbackOnly(udpApiAddr.host) && !Controller::trustsLocalClients()) {
      if (!warned) {
        FAIL_MSG(
          "Not opening the local UDP API on %s: that address is not loopback, which needs MIST_API_TRUST_LOCAL=1; "
          "using localhost instead",
          udpApiAddr.host.size() ? udpApiAddr.host.c_str() : "all interfaces");
      }
      udpApiAddr.host = "localhost";
    }
    boundPort = uSock.bind(udpApiAddr.getPort(), udpApiAddr.host);
    if (!boundPort) {
      boundPort = uSock.bind(0, udpApiAddr.host);
      if (!boundPort) {
        std::stringstream newHost;
        char ranNums[3];
        Util::getRandomBytes(ranNums, 3);
        newHost << "127." << (int)ranNums[0] << "." << (int)ranNums[1] << "." << (int)ranNums[2];
        boundPort = uSock.bind(0, newHost.str());
        if (!boundPort) {
          WARN_MSG("Could not open local UDP API socket; scheduling retry");
          warned = true;
          return 10000;
        }
        WARN_MSG("Could not open UDP API port on any port on %s - bound instead to %s", udpApiAddr.host.c_str(),
                 uSock.getBoundAddr().toString().c_str());
      } else {
        WARN_MSG("Could not open local UDP API socket on %s:%" PRIu16 " - bound to ephemeral port %" PRIu16 " instead",
                 udpApiAddr.host.c_str(), udpApiAddr.getPort(), boundPort);
      }
    } else {
      if (warned) {
        WARN_MSG("Local UDP API bound successfully on %s", uSock.getBoundAddr().toString().c_str());
      } else {
        INFO_MSG("Local UDP API bound on %s", uSock.getBoundAddr().toString().c_str());
      }
    }
    HTTP::URL boundAddr;
    boundAddr.protocol = "udp";
    boundAddr.setPort(boundPort);
    boundAddr.host = uSock.getBoundAddr().host();
    {
      std::lock_guard<std::mutex> guard(Controller::configMutex);
      Controller::udpApiBindAddr = boundAddr.getUrl();
      Controller::writeConfig();
    }
    uSock.allocateDestination();
    Util::Procs::socketList.insert(uSock.getSock());
    Controller::E.addSocket(uSock.getSock(), [&](void *) {
      while (uSock.Receive()) {
        JSON::Value Request(PARSEJSON, uSock.data, uSock.data.size());
        if (Util::printDebugLevel >= DLVL_MEDIUM) {
          // Whatever is sent can hold secrets: tokens, passwords, and addresses in a configuration.
          JSON::Value shown = Request;
          for (const char *name : {"certbot_token", "process_token", "authorize", "config", "config_restore"}) {
            if (shown.isMember(name)) { shown[name] = "(hidden)"; }
          }
          MEDIUM_MSG("UDP API: %s", shown.toString().c_str());
        }
        Request["minimal"] = true;
        JSON::Value Response;
        if (Request.isObject()) {
          std::lock_guard<std::mutex> guard(Controller::configMutex);
          Controller::handleUDPCommands(Request, Response);
          // Only reply if the request does not come from our own port (prevent loops)
          if (!Response.isNull() && uSock.getRemoteAddr().port() != boundPort) { uSock.SendNow(Response.toString()); }
        } else {
          WARN_MSG("Invalid API command received over UDP: %s", (const char *)uSock.data);
        }
      }
    }, 0);
    return 0;
  };
  attemptBind();
  // Retry bind every 10s if needed
  if (!boundPort) { Controller::E.addInterval(attemptBind, 10000); }

  Controller::conf.activate();
  // activate() marks the controller active again; a stop requested while it was starting up still applies.
  if (Util::Config::stopRequested()) { Controller::conf.is_active = false; }

#ifdef UPDATER
  Controller::E.addInterval(Controller::updaterCheck, 3600000);
  if (Controller::conf.getBool("update")) {
    Controller::rollingUpdate();
    Controller::updaterCheck();
  }
#endif

  // Read the running sessions before answering any API request. After a rolling restart the streams kept
  // running; an answer given before the first statistics pass would list none of them.
  Controller::runStats();

  // start main event loop
  LOG_MSG("CONF", "Controller started");
  while (Controller::conf.is_active) {
    // Handle events
    Controller::E.await(5000);

    // Catch up on logs
    Controller::logParser();

    // Check if we're shutting down, if so, check SYSTEM_STOP trigger and allow cancelling it
    if (!Controller::conf.is_active) {
      if (Triggers::shouldTrigger("SYSTEM_STOP")) {
        if (!Triggers::doTrigger("SYSTEM_STOP", Util::exitReason)) {
          Controller::conf.is_active = true;
          Util::Config::stop_requested = false;
          Util::Config::is_restarting = false;
          LOG_MSG("CONF", "Shutdown prevented by SYSTEM_STOP trigger");
        }
      }
    }
  }

  INFO_MSG("Shutdown reason: %s", Util::exitReason);

  Controller::deinitStats();
  Controller::deinitPushCheck();
  Controller::variableDeinit();
  Controller::discoveryDeinit();
  if (Util::Config::is_restarting) {
    Controller::prepareActiveConnectorsForReload();
  } else {
    Controller::prepareActiveConnectorsForShutdown();
  }

  Controller::removeUDPTokens();
  // write config
  Controller::writeConfigToDisk(true);
  // stop all child processes
  Util::Procs::StopAll();
  // give everything some time to print messages
  Util::wait(100);
  std::cout << "Killed all processes, wrote config to disk. Exiting." << std::endl;
  if (Util::Config::is_restarting) { return 42; }

#ifdef SSL
  if (Controller::isTLSEnabled) {
    // Free all the mbedtls structures
    mbedtls_x509_crt_free(&srvcert);
    mbedtls_pk_free(&pkey);
    mbedtls_ssl_config_free(&sslConf);
    mbedtls_ctr_drbg_free(&ctr_drbg);
    mbedtls_entropy_free(&entropy);
    Controller::isTLSEnabled = false;
  }
#endif

  // close logInput to make the log reading thread exit, then join it
  logThread.stop();

  // Finally de-allocate storage - the log thread uses these structures
  Controller::deinitStorage(Util::Config::is_restarting);
  return 0;
}

/// Controller entry point - either starts main_loop or runs a child process that does.
int main(int argc, char **argv){
#ifdef __CYGWIN__
  // Cygwin is weird and the file permissions often get messed up somehow for different Windows account types.
  // This sets the umask to zero, meaning all file permissions are set wide open.
  // Not sure if this is the right way, but it seems to help!
  umask(0);
#endif

#ifdef DOCKERRUN 
  // Docker-specific code to run any command passed to the controller
  if(argc > 1) {
    char *path = getenv("PATH");
    std::deque<std::string> paths;
    if (path) {
      Util::splitString(path, ':', paths);
    } else {
      paths.emplace_back("/usr/local/bin/");
      paths.emplace_back("/usr/bin/");
    }

    for (const std::string &p : paths) {
      struct stat buf;
      if(stat((p + '/' + argv[1]).c_str(), &buf)) continue;
      if (buf.st_mode & S_IXOTH) execvp(argv[1], argv + 1);
    }
  }
#endif

  takeEnvAccount();

  Controller::conf = Util::Config(argv[0]);
  Util::Config::binaryType = Util::CONTROLLER;

  // The argument parser in main_loop prints the version or usage text and exits; answering
  // there directly keeps such a request from ever starting an angel or a controller.
  if (Util::Config::informationRequested(argc, argv)) { return main_loop(argc, argv); }

  Controller::conf.activate();
  Controller::conf.setMutexAborter(&Controller::configMutex);

  // CTRL_ATHEIST holds the PID of the angel that started this controller. A process whose parent
  // is not that angel (for example one that inherited the variable) becomes the angel itself.
  // The match is on the PID, not on the executable's name, so a controller started under another
  // name (a symlink, /proc/<pid>/exe) still recognises its angel instead of starting another one.
  if (const char *angel = getenv("CTRL_ATHEIST")) {
    char *end = 0;
    long long angelPid = strtoll(angel, &end, 10);
    if (end == angel || *end || angelPid != (long long)getppid()) {
      WARN_MSG("Started by process %lld instead of angel %s: the student becomes the master", (long long)getppid(), angel);
      unsetenv("CTRL_ATHEIST");
    }
  }

  // If we're the child process _or_ we're running without angel process, go into the true main loop now.
  if (getenv("ATHEIST") || getenv("CTRL_ATHEIST")) { return main_loop(argc, argv); }

  // We're the angel process - set the environment variable indicating such and start child processes in a loop.
  setenv("CTRL_ATHEIST", std::to_string(getpid()).c_str(), 1);

  // Handle signals as parent
  Util::Procs::setHandler();
  {
    struct sigaction new_action;
    new_action.sa_sigaction = handleUSR1Parent;
    sigemptyset(&new_action.sa_mask);
    new_action.sa_flags = 0;
    sigaction(SIGUSR1, &new_action, NULL);
  }

  uint64_t reTimer = 0;
  while (Controller::conf.is_active){
    exportEnvAccount();
    pid_t pid = Util::Procs::StartPiped(argv);
    unexportEnvAccount();
#ifdef __CYGWIN__
    setenv("NO_WIPE_SHM", "1", 1);
#endif
    if (pid <= 0) {
      FAIL_MSG("Unable to spawn controller process!");
      return 2;
    }
    // wait for the process to exit
    int status;
    while (waitpid(pid, &status, 0) != pid && errno == EINTR){
      if (Util::Config::is_restarting){
        Controller::conf.is_active = true;
        kill(pid, SIGUSR1);
      }
      if (!Controller::conf.is_active){
        INFO_MSG("Shutting down controller because of signal interrupt...");
        Util::Procs::Stop(pid);
      }
      continue;
    }
    // if the exit was clean, don't restart it
    if (WIFEXITED(status) && (WEXITSTATUS(status) == 0) && !Util::Config::is_restarting){
      MEDIUM_MSG("Controller shut down cleanly");
      break;
    }
    if ((WIFEXITED(status) && WEXITSTATUS(status) == 42) || Util::Config::is_restarting){
      WARN_MSG("Refreshing angel process for update");
      unsetenv("CTRL_ATHEIST");
      std::string myFile = Util::getMyPath() + "MistController";
      exportEnvAccount();
      execvp(myFile.c_str(), argv);
      unexportEnvAccount();
      FAIL_MSG("Error restarting: %s", strerror(errno));
    }
    Util::Config::is_restarting = false;
    INFO_MSG("Controller uncleanly shut down! Restarting in %" PRIu64 "...", reTimer);
    Util::wait(reTimer);
    reTimer += 1000;
  }
  return 0;
}
