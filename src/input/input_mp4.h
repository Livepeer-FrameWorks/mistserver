#include "input.h"
#include <mist/dtsc.h>
#include <mist/urireader.h>
#include <mist/mp4.h>
#include <mist/mp4_stream.h>
#include <mist/mp4_generic.h>
namespace Mist{
  inline bool mp4IncompleteReadMayRecover(size_t sourceSize, uint64_t bufferedEnd) {
    return sourceSize == std::string::npos || sourceSize > bufferedEnd;
  }

  class InputMP4 : public Input, public Util::DataCallback {
  public:
    InputMP4(Util::Config *cfg);
    virtual void dataCallback(const char *ptr, size_t size);
    virtual size_t getDataCallbackPos() const;

  protected:
    // Private Functions
    bool checkArguments();
    bool preRun();
    bool readHeader();
    bool needHeader();
    /// The header is built from the sample tables (and every fragment), so it lists every frame.
    bool headerIndexComplete() { return true; }
    void getNext(size_t idx = INVALID_TRACK_ID);
    void seek(uint64_t seekTime, size_t idx = INVALID_TRACK_ID);
    bool shiftTo(size_t pos, size_t len);
    bool subtitleLength(uint64_t textPosition, uint32_t & length);

    HTTP::URIReader inFile;
    Util::ResizeablePointer readBuffer;
    uint64_t readPos;
    uint64_t moovPos;
    uint64_t bps;
    uint64_t nextBox;

    MP4::TrackHeader &headerData(size_t trackID);

    std::deque<MP4::TrackHeader> trackHeaders;
    std::set<MP4::PartTime> curPositions;
    /// A sample of a moov-indexed track as its header returned it, with the time of the sample
    /// before it when that one was read just before.
    struct SampleRead {
        MP4::PartTime part;
        bool valid = false;
        bool previousKnown = false; ///< Whether previousTime holds, or the sample is the first one.
        uint64_t previousTime = 0;
        /// Whether this sample is the first one at or after the given time.
        bool firstAtOrAfter(uint64_t time) const {
          return valid && part.time >= time && previousKnown && (!part.index || previousTime < time);
        }
    };
    /// Per track ID, the last two samples its header returned. The header reads its sample tables
    /// forward from the last one; going back to an earlier sample starts them over from the first.
    std::map<size_t, std::pair<SampleRead, SampleRead>> samplesRead;
    void noteSampleRead(size_t trackID, const MP4::PartTime & part);
    /// Whether the whole sample lies within the source file as far as its size is known.
    bool partInFile(const MP4::PartTime & part) {
      return inFile.getSize() == std::string::npos || part.bpos + part.size <= inFile.getSize();
    }
  };
}// namespace Mist

typedef Mist::InputMP4 mistIn;
