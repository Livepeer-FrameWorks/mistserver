#include "input.h"
#include <mist/dtsc.h>
#include <mist/procs.h>

namespace Mist{
  class InputH264 : public Input{
  public:
    InputH264(Util::Config *cfg);

  protected:
    virtual bool needHeader(){return false;}
    bool checkArguments();
    void getNext(size_t idx = INVALID_TRACK_ID);
    bool takeNal(std::string & nal);
    bool fillFrame();
    Socket::Connection myConn;
    std::string ppsInfo;
    std::string spsInfo;
    uint64_t frameCount;
    std::string annexB; ///< source data read but not yet taken as NAL units
    size_t annexBScanned = 0; ///< bytes of annexB already searched for a start code that ends a unit
    bool sourceEnded = false; ///< the source reached its end: what annexB holds is all that is left
    std::string frameNals; ///< the length-prefixed NAL units of the frame being collected
    bool frameHasSlice = false;
    bool frameKey = false;
    bool replayPacket = false; ///< thisPacket is the first frame, read while waiting for init data
    // Empty defaults
    bool openStreamSource();
    /// Closes the pipe of the source, so a writer blocked on it ends with this input.
    void closeStreamSource() { myConn.close(); }
    void parseStreamHeader();
    void seek(uint64_t seekTime, size_t idx = INVALID_TRACK_ID){}
    bool needsLock(){return false;}
    uint64_t startTime;
    pid_t inputProcess;
    std::string inputProgram; ///< the program inputProcess runs, as the log names it
    Util::ErrorTail inputErrors; ///< what inputProcess last wrote to its stderr
    uint32_t waitsSinceData;
    size_t tNumber;
  };
}// namespace Mist

typedef Mist::InputH264 mistIn;
