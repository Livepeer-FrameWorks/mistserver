#pragma once
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <string>

#include "bitfields.h"
#include "bitstream.h"
#include "nal.h"

namespace h264{

  std::deque<nalu::nalData> analysePackets(const char *data, size_t len);

  /// Struct containing pre-calculated metadata of an SPS nal unit. Width and height in pixels, fps
  /// in Hz
  struct SPSMeta{
    uint32_t width;
    uint32_t height;
    double fps;
    uint8_t profile;
    uint8_t level;
    bool sep_col_plane;
    uint8_t cnt_type;
    bool gaps;     ///< Gaps in frame num allowed flag
    bool mbs_only; ///< MBS only flag
    uint16_t log2_max_frame_num;
    uint16_t log2_max_order_cnt;
    uint16_t max_ref_frames; ///< Maximum number of reference frames
  };

  /// Class for analyzing generic nal units
  class NAL{
  public:
    NAL();
    NAL(std::string &InputData);
    bool ReadData(std::string &InputData, bool raw = false);
    std::string AnnexB(bool LongIntro = false);
    std::string SizePrepended();
    int Type();
    std::string getData();

  protected:
    uint32_t chroma_format_idc; ///< the value of chroma_format_idc
    std::string MyData;         ///< The h264 nal unit data
  };

  /// Special instance of NAL class for analyzing SPS nal units
  class SPS : public NAL{
  public:
    SPS() : NAL(){}
    SPS(std::string &InputData, bool raw = false);
    SPSMeta getCharacteristics();
    void analyzeSPS();
  };

  /// Special instance of NAL class for analyzing PPS nal units
  class PPS : public NAL{
  public:
    PPS() : NAL(){}
    PPS(std::string &InputData) : NAL(InputData){}
    void analyzePPS();
  };

  class sequenceParameterSet {
    public:
      sequenceParameterSet(const char *ptr, size_t len);
      operator bool() const { return valid; }
      SPSMeta chars;
      bool valid;
  };

  class initData {
    public:
      initData(const std::string & data) : initData(data.data(), data.size()) {}
      initData(const char *ptr, size_t len);
      operator bool() const { return valid; }
      uint8_t profile{0};
      uint8_t constraints{0};
      uint8_t level{0};
      uint8_t NALULen{0};
      uint32_t width{0};
      uint32_t height{0};
      double fps{0};
      bool valid{false};
  };

  /// Converts Annex B SPS/PPS initialization data to AVCDecoderConfigurationRecord format.
  std::string initFromAnnexB(const char *ptr, size_t len);

  bool isKeyframe(const char *data, uint32_t len);

  class nalUnit{
  public:
    nalUnit(const char *data, size_t len) : payload(data, len){}
    virtual ~nalUnit(){}

    uint8_t getType(){return payload[0] & 0x1F;}
    size_t getSize(){return payload.size();}
    virtual void toPrettyString(std::ostream & out);
    void write(std::ostream &out){
      // always writes in annex_b style
      out.write("\000\000\000\001", 4);
      out.write(payload.data(), payload.size());
    }
    virtual std::string generate(){return "";}
    virtual void setSPSNumber(size_t newNumber){}
    virtual void setPPSNumber(size_t newNumber){}

    std::string payload;
  };

  class hrd_parameters{
  public:
    hrd_parameters(){}
    hrd_parameters(Utils::bitstream &bs);
    void toPrettyString(std::ostream &out, size_t indent = 0);

    uint64_t cpbCntMinus1;
    uint8_t bitRateScale;
    uint8_t cpbSizeScale;
  };

  class vui_parameters{
  public:
    vui_parameters(){}
    vui_parameters(Utils::bitstream &bs);
    void generate(Utils::bitWriter &bw);
    void toPrettyString(std::ostream &out, size_t indent = 0);

    bool aspectRatioInfoPresentFlag{false};
    uint8_t aspectRatioIdc{0};
    uint16_t sarWidth{0};
    uint16_t sarHeight{0};
    bool overscanInfoPresentFlag{false};
    bool overscanAppropriateFlag{false};
    bool videoSignalTypePresentFlag{false};
    uint8_t videoFormat{0};
    bool videoFullRangeFlag{false};
    bool colourDescriptionPresentFlag{false};
    uint8_t colourPrimaries{0};
    uint8_t transferCharacteristics{0};
    uint8_t matrixCoefficients{0};
    bool chromaLocInfoPresentFlag{false};
    uint64_t chromaSampleLocTypeTopField{0};
    uint64_t chromaSampleLocTypeBottomField{0};
    bool timingInfoPresentFlag{false};
    uint32_t numUnitsInTick{0};
    uint32_t timeScale{0};
    bool fixedFrameRateFlag{false};
    bool nalHrdParametersPresentFlag{false};

    bool vclHrdParametersPresentFlag{false};

    bool lowDelayHrdFlag{false};
    bool picStructPresentFlag{false};
    bool bitstreamRestrictionFlag{false};
    bool motionVectorsOverPicBoundariesFlag{false};
    uint64_t maxBytesPerPicDenom{0};
    uint64_t maxBitsPerMbDenom{0};
    uint64_t log2MaxMvLengthHorizontal{0};
    uint64_t log2MaxMvLengthVertical{0};
    uint64_t numReorderFrames{0};
    uint64_t maxDecFrameBuffering{0};
    double derived_fps{0};
  };

  class spsUnit : public nalUnit{
  public:
    spsUnit(const char *data, size_t len);
    ~spsUnit(){
      if (scalingListPresentFlags != NULL){free(scalingListPresentFlags);}
    }
    const char* profile();
    const char* level();
    const char *chroma();
    std::string generate();
    void toPrettyString(std::ostream &out);
    void scalingList(uint64_t *scalingList, size_t sizeOfScalingList,
                     bool &useDefaultScalingMatrixFlag, Utils::bitstream &bs);
    void setSPSNumber(size_t newNumber);
    uint8_t profileIdc{0};
    bool constraintSet0Flag{false};
    bool constraintSet1Flag{false};
    bool constraintSet2Flag{false};
    bool constraintSet3Flag{false};
    bool constraintSet4Flag{false};
    bool constraintSet5Flag{false};
    uint8_t levelIdc{0};
    uint64_t seqParameterSetId{0};

    uint64_t chromaFormatIdc{0};
    bool separateColourPlaneFlag{false};
    uint64_t bitDepthLumaMinus8{0};
    uint64_t bitDepthChromaMinus8{0};
    bool qpprimeYZeroTransformBypassFlag{false};
    bool seqScalingMatrixPresentFlag{false};
    // Here go scaling lists
    uint8_t *scalingListPresentFlags;

    uint64_t **scalingList4x4;
    bool *useDefaultScalingMatrix4x4Flag;
    uint64_t **scalingList8x8;
    bool *useDefaultScalingMatrix8x8Flag;

    uint64_t log2MaxFrameNumMinus4{0};
    uint64_t picOrderCntType{0};
    uint64_t log2MaxPicOrderCntLsbMinus4{0};

    // Here go values for pic_order_cnt_type == 1

    uint64_t maxNumRefFrames{0};
    bool gapsInFrameNumValueAllowedFlag{false};
    uint64_t picWidthInMbsMinus1{0};
    uint64_t picHeightInMapUnitsMinus1{0};
    bool frameMbsOnlyFlag{false};
    bool mbAdaptiveFrameFieldFlag{false};
    bool direct8x8InferenceFlag{false};
    bool frameCroppingFlag{false};
    uint64_t frameCropLeftOffset{0};
    uint64_t frameCropRightOffset{0};
    uint64_t frameCropTopOffset{0};
    uint64_t frameCropBottomOffset{0};
    bool vuiParametersPresentFlag{false};

    vui_parameters vuiParams;

    // DERIVATIVE VALUES
    uint8_t derived_subWidthC{0};
    uint8_t derived_subHeightC{0};
    uint8_t derived_mbWidthC{0};
    uint8_t derived_mbHeightC{0};
    uint64_t derived_bitDepth_Y{0};
    uint64_t derived_qpBdOffset_Y{0};
    uint64_t derived_bitDepth_C{0};
    uint64_t derived_qpBdOffset_C{0};
    uint64_t derived_rawMbBits{0};
    uint64_t derived_maxFrameNum{0};
    uint64_t derived_maxPicOrderCntLsb{0};
    uint64_t derived_picWidthInMbs{0};
    uint64_t derived_picWidthInSamples_L{0};
    uint64_t derived_picWidthInSamples_C{0};
    uint64_t derived_picHeightInMapUnits{0};
    uint64_t derived_picSizeInMapUnits{0};
    uint64_t derived_frameHeightInMbs{0};
    size_t derived_scalingListSize{0};
    size_t derived_scalingList4x4Amount{0};
    size_t derived_scalingList8x8Amount{0};
  };
  bool ppsValidate(const char *data, size_t len);
  class ppsUnit : public nalUnit{
  public:
    ppsUnit(const char *data, size_t len, uint8_t chromaFormatIdc = 0);
    ~ppsUnit(){
      if (picScalingMatrixPresentFlags != NULL){free(picScalingMatrixPresentFlags);}
    }
    void scalingList(uint64_t *scalingList, size_t sizeOfScalingList,
                     bool &useDefaultScalingMatrixFlag, Utils::bitstream &bs);
    void setPPSNumber(size_t newNumber);
    void setSPSNumber(size_t newNumber);
    void toPrettyString(std::ostream &out);
    std::string generate();

    uint64_t picParameterSetId;
    uint64_t seqParameterSetId;
    bool entropyCodingModeFlag;
    bool bottomFieldPicOrderInFramePresentFlag;
    uint64_t numSliceGroupsMinus1;
    uint64_t numrefIdx10DefaultActiveMinus1;
    uint64_t numrefIdx11DefaultActiveMinus1;
    bool weightedPredFlag;
    uint8_t weightedBipredIdc;
    int64_t picInitQpMinus26;
    int64_t picInitQsMinus26;
    int64_t chromaQpIndexOffset;
    bool deblockingFilterControlPresentFlag;
    bool constrainedIntraPredFlag;
    bool redundantPicCntPresentFlag;
    bool transform8x8ModeFlag;
    bool picScalingMatrixPresentFlag;
    // Here go scaling lists
    uint8_t *picScalingMatrixPresentFlags;

    uint64_t **scalingList4x4;
    bool *useDefaultScalingMatrix4x4Flag;
    uint64_t **scalingList8x8;
    bool *useDefaultScalingMatrix8x8Flag;

    int64_t secondChromaQpIndexOffset;

    size_t derived_scalingListSize;
    size_t derived_scalingList4x4Amount;
    size_t derived_scalingList8x8Amount;

    bool status_moreRBSP;
  };
  class codedSliceUnit : public nalUnit{
  public:
    codedSliceUnit(const char *data, size_t len);
    void setPPSNumber(size_t newNumber);
    void toPrettyString(std::ostream &out);

    uint64_t firstMbInSlice;
    uint64_t sliceType;
    uint64_t picParameterSetId;
  };

  class seiUnit : public nalUnit{
  public:
    seiUnit(const char *data, size_t len);
    void toPrettyString(std::ostream & out);
  };

  nalUnit *nalFactory(FILE *in, bool annexb = true);
  nalUnit *nalFactory(const char *data, size_t len, size_t &offset, bool annexb = true);
}// namespace h264
