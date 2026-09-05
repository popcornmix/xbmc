/*
 *  Copyright (C) 2017-2018 Team Kodi
 *  This file is part of Kodi - https://kodi.tv
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSES/README.md for more information.
 */

#include "DVDVideoCodecDRMPRIME.h"

#include "ServiceBroker.h"
#include "cores/FFmpeg.h"
#include "cores/VideoPlayer/Buffers/VideoBufferDMA.h"
#include "cores/VideoPlayer/Buffers/VideoBufferDRMPRIME.h"
#include "cores/VideoPlayer/Buffers/VideoBufferPoolDMA.h"
#include "cores/VideoPlayer/DVDCodecs/DVDCodecs.h"
#include "cores/VideoPlayer/DVDCodecs/DVDFactoryCodec.h"
#include "settings/Settings.h"
#include "settings/SettingsComponent.h"
#include "settings/lib/Setting.h"
#include "threads/SingleLock.h"
#include "utils/CPUInfo.h"
#include "utils/StringUtils.h"
#include "utils/SystemInfo.h"
#include "utils/log.h"

#include <algorithm>

#if defined(HAVE_GBM)
#include "windowing/gbm/WinSystemGbm.h"
#endif

extern "C"
{
#include <libavcodec/avcodec.h>
#include <libavfilter/buffersink.h>
#include <libavfilter/buffersrc.h>
#include <libavutil/error.h>
#include <libavutil/imgutils.h>
#include <libavutil/mathematics.h>
#include <libavutil/opt.h>
#include <libavutil/pixdesc.h>
}

namespace
{

constexpr const char* SETTING_VIDEOPLAYER_USEPRIMEDECODERFORHW{"videoplayer.useprimedecoderforhw"};
constexpr const char* SETTING_VIDEOPLAYER_ALLOWHWDEINTERLACE{"videoplayer.primeallowhwdeinterlace"};

const std::string DEINT_FILTER_HW{"deinterlace_v4l2m2m"};
const std::string DEINT_FILTER_SW{"bwdif=1:-1:1"};

static void ReleaseBuffer(void* opaque, uint8_t* data)
{
  CVideoBufferDMA* buffer = static_cast<CVideoBufferDMA*>(opaque);
  buffer->Release();
}

static void AlignedSize(AVCodecContext* avctx, int& width, int& height)
{
  int w = width;
  int h = height;
  AVFrame picture;
  int unaligned;
  int stride_align[AV_NUM_DATA_POINTERS];

  avcodec_align_dimensions2(avctx, &w, &h, stride_align);

  do
  {
    // NOTE: do not align linesizes individually, this breaks e.g. assumptions
    // that linesize[0] == 2*linesize[1] in the MPEG-encoder for 4:2:2
    av_image_fill_linesizes(picture.linesize, avctx->pix_fmt, w);
    // increase alignment of w for next try (rhs gives the lowest bit set in w)
    w += w & ~(w - 1);

    unaligned = 0;
    for (int i = 0; i < 4; i++)
      unaligned |= picture.linesize[i] % stride_align[i];
  } while (unaligned);

  width = w;
  height = h;
}

bool SupportsDRM()
{
  AVHWDeviceType type = AV_HWDEVICE_TYPE_NONE;
  while ((type = av_hwdevice_iterate_types(type)) != AV_HWDEVICE_TYPE_NONE)
  {
    if (type == AV_HWDEVICE_TYPE_DRM)
      return true;
  }

  return false;
}

} // namespace

CDVDVideoCodecDRMPRIME::CDVDVideoCodecDRMPRIME(CProcessInfo& processInfo)
  : CDVDVideoCodec(processInfo)
{
  m_pFrame = av_frame_alloc();
  m_pFilterFrame = av_frame_alloc();
  m_pBaseViewFrame = av_frame_alloc();
  m_pDependentViewFrame = av_frame_alloc();
  m_hwVideoBufferPool = std::make_shared<CVideoBufferPoolDRMPRIMEFFmpeg>();
}

CDVDVideoCodecDRMPRIME::~CDVDVideoCodecDRMPRIME()
{
  av_frame_free(&m_pFrame);
  av_frame_free(&m_pFilterFrame);
  av_frame_free(&m_pBaseViewFrame);
  av_frame_free(&m_pDependentViewFrame);
  FilterClose();
  avcodec_free_context(&m_pCodecContext);
}

std::unique_ptr<CDVDVideoCodec> CDVDVideoCodecDRMPRIME::Create(CProcessInfo& processInfo)
{
  if (CServiceBroker::GetSettingsComponent()->GetSettings()->GetBool(
          CSettings::SETTING_VIDEOPLAYER_USEPRIMEDECODER))
    return std::make_unique<CDVDVideoCodecDRMPRIME>(processInfo);

  return nullptr;
}

void CDVDVideoCodecDRMPRIME::Register()
{
  if (!SupportsDRM())
  {
    CLog::Log(LOGINFO, "CDVDVideoCodecDRMPRIME: FFMPEG has no libdrm support");
    return;
  }

  auto settingsComponent = CServiceBroker::GetSettingsComponent();
  if (!settingsComponent)
    return;

  auto settings = settingsComponent->GetSettings();
  if (!settings)
    return;

  auto setting = settings->GetSetting(CSettings::SETTING_VIDEOPLAYER_USEPRIMEDECODER);
  if (!setting)
  {
    CLog::Log(LOGERROR, "Failed to load setting for: {}",
              CSettings::SETTING_VIDEOPLAYER_USEPRIMEDECODER);
    return;
  }

  // DRM PRIME isn't supported on x86, so it's only offered there to turn it off
  const bool visible = CSysInfo::GetBuildTargetCpuFamily() != "x86" ||
                       settings->GetBool(CSettings::SETTING_VIDEOPLAYER_USEPRIMEDECODER);
  setting->SetVisible(visible);

  setting = settings->GetSetting(SETTING_VIDEOPLAYER_USEPRIMEDECODERFORHW);
  if (!setting)
  {
    CLog::Log(LOGERROR, "Failed to load setting for: {}", SETTING_VIDEOPLAYER_USEPRIMEDECODERFORHW);
    return;
  }

  setting->SetVisible(visible);

  setting = settings->GetSetting(SETTING_VIDEOPLAYER_ALLOWHWDEINTERLACE);
  if (!setting)
  {
    CLog::Log(LOGERROR, "Failed to load setting for: {}", SETTING_VIDEOPLAYER_ALLOWHWDEINTERLACE);
    return;
  }

  setting->SetVisible(true);

  CDVDFactoryCodec::RegisterHWVideoCodec("drm_prime", CDVDVideoCodecDRMPRIME::Create);
}

static bool IsSupportedHwFormat(const enum AVPixelFormat fmt)
{
  bool hw = CServiceBroker::GetSettingsComponent()->GetSettings()->GetBool(
      SETTING_VIDEOPLAYER_USEPRIMEDECODERFORHW);

  return fmt == AV_PIX_FMT_DRM_PRIME && hw;
}

static bool IsSupportedSwFormat(const enum AVPixelFormat fmt)
{
  return fmt == AV_PIX_FMT_YUV420P || fmt == AV_PIX_FMT_YUVJ420P || fmt == AV_PIX_FMT_YUV422P ||
         fmt == AV_PIX_FMT_YUVJ422P || fmt == AV_PIX_FMT_YUV444P || fmt == AV_PIX_FMT_YUVJ444P;
}

static const AVCodecHWConfig* FindHWConfig(const AVCodec* codec)
{
  if (!CServiceBroker::GetSettingsComponent()->GetSettings()->GetBool(
          SETTING_VIDEOPLAYER_USEPRIMEDECODERFORHW))
    return nullptr;

  const AVCodecHWConfig* config = nullptr;
  for (int n = 0; (config = avcodec_get_hw_config(codec, n)); n++)
  {
    if (!IsSupportedHwFormat(config->pix_fmt))
      continue;

    if ((config->methods & AV_CODEC_HW_CONFIG_METHOD_HW_DEVICE_CTX) ||
        (config->methods & AV_CODEC_HW_CONFIG_METHOD_INTERNAL))
      return config;
  }

  return nullptr;
}

static const AVCodec* FindDecoder(CDVDStreamInfo& hints)
{
  const AVCodec* codec = nullptr;
  void* i = 0;

  // No hardware decoder handles the dependent layer of a multiview stream, so
  // decoding both eyes means the software decoder.
  if (!(hints.codecOptions & CODEC_FORCE_SOFTWARE) && !hints.multiview)
    while ((codec = av_codec_iterate(&i)))
    {
      if (!av_codec_is_decoder(codec))
        continue;
      if (codec->id != hints.codec)
        continue;

      const AVCodecHWConfig* config = FindHWConfig(codec);
      if (config)
        return codec;
    }

  return avcodec_find_decoder(hints.codec);
}

enum AVPixelFormat CDVDVideoCodecDRMPRIME::GetFormat(struct AVCodecContext* avctx,
                                                     const enum AVPixelFormat* fmt)
{
  CDVDVideoCodecDRMPRIME* ctx = static_cast<CDVDVideoCodecDRMPRIME*>(avctx->opaque);

  for (int n = 0; fmt[n] != AV_PIX_FMT_NONE; n++)
  {
    // A hwaccel is offered here as its own pixel format rather than as its own
    // decoder, so this is the only place it can be turned down. None of them
    // decode the dependent layer of a multiview stream.
    if (ctx->m_multiview && fmt[n] == AV_PIX_FMT_DRM_PRIME)
      continue;

    const AVPixFmtDescriptor* desc = av_pix_fmt_desc_get(fmt[n]);
    if (IsSupportedHwFormat(fmt[n]) || (desc && !(desc->flags & AV_PIX_FMT_FLAG_HWACCEL)))
      return fmt[n];
  }

  std::vector<std::string> formats;
  for (int n = 0; fmt[n] != AV_PIX_FMT_NONE; n++)
  {
    formats.emplace_back(av_get_pix_fmt_name(fmt[n]));
  }
  CLog::Log(LOGERROR, "CDVDVideoCodecDRMPRIME::{} - no supported pixel formats: {}", __FUNCTION__,
            StringUtils::Join(formats, ", "));

  return AV_PIX_FMT_NONE;
}

int CDVDVideoCodecDRMPRIME::GetBuffer(struct AVCodecContext* avctx, AVFrame* frame, int flags)
{
  AVPixelFormat pix_fmt = static_cast<AVPixelFormat>(frame->format);
  if (IsSupportedSwFormat(pix_fmt))
  {
    int width = frame->width;
    int height = frame->height;

    AlignedSize(avctx, width, height);

    int size;
    switch (pix_fmt)
    {
      case AV_PIX_FMT_YUV420P:
      case AV_PIX_FMT_YUVJ420P:
        size = width * height * 3 / 2;
        break;
      case AV_PIX_FMT_YUV422P:
      case AV_PIX_FMT_YUVJ422P:
        size = width * height * 2;
        break;
      case AV_PIX_FMT_YUV444P:
      case AV_PIX_FMT_YUVJ444P:
        size = width * height * 3;
        break;
      default:
        return -1;
    }

    CDVDVideoCodecDRMPRIME* ctx = static_cast<CDVDVideoCodecDRMPRIME*>(avctx->opaque);
    CVideoBufferDMA* buffer = nullptr;
    {
      // ffmpeg serializes get_buffer2 even with frame threading, and the codec's own
      // accesses are safe because avcodec flush/free join the frame threads first, but
      // alloc_filter_frame() comes in on the codec's thread, so the pools need guarding.
      const auto key = std::make_pair(pix_fmt, size);
      std::unique_lock lock(ctx->m_swVideoBufferPoolsSection);

      auto& pool = ctx->m_swVideoBufferPools[key];
      if (!pool)
      {
        pool = std::make_shared<CVideoBufferPoolDMA>();
        pool->Configure(pix_fmt, size);
      }

      if (!pool->IsConfigured())
      {
        // don't leave an unusable pool behind to poison every later request for this size
        ctx->m_swVideoBufferPools.erase(key);
        return -1;
      }

      buffer = pool->Get();
    }

    if (!buffer)
      return -1;

    frame->opaque = static_cast<void*>(buffer);
    frame->opaque_ref =
        av_buffer_create(nullptr, 0, ReleaseBuffer, frame->opaque, AV_BUFFER_FLAG_READONLY);

    buffer->Export(frame, width, height);
    buffer->SyncStart();

    return 0;
  }

  return avcodec_default_get_buffer2(avctx, frame, flags);
}

bool CDVDVideoCodecDRMPRIME::Open(CDVDStreamInfo& hints, CDVDCodecOptions& options)
{
  const AVCodec* pCodec = FindDecoder(hints);
  if (!pCodec)
  {
    CLog::Log(LOGDEBUG, "CDVDVideoCodecDRMPRIME::{} - unable to find decoder for codec {}",
              __FUNCTION__, hints.codec);
    return false;
  }

  CLog::Log(LOGINFO, "CDVDVideoCodecDRMPRIME::{} - using decoder {}", __FUNCTION__,
            pCodec->long_name ? pCodec->long_name : pCodec->name);

  m_pCodecContext = avcodec_alloc_context3(pCodec);
  if (!m_pCodecContext)
    return false;

  m_hints = hints;
  m_hdr10Plus = false;

  m_multiview = false;
  m_multiviewPairer.Reset();
  m_stereoMode.clear();
  if (hints.multiview)
  {
    // Ask for every coded view rather than just the base layer. The views come
    // out as separate frames sharing one pts, and are handed on a buffer each,
    // or packed side by side while a filter chain is up.
    if (av_opt_set(m_pCodecContext, "view_ids", "-1", AV_OPT_SEARCH_CHILDREN) < 0)
    {
      CLog::Log(LOGWARNING,
                "CDVDVideoCodecDRMPRIME::{} - decoder has no multiview support, playing the base "
                "view only",
                __FUNCTION__);
      // The demuxer advertised a stereoscopic layout this decoder was expected to
      // produce. It is not going to, so say so rather than let the renderer show
      // a single view as though it were two.
      m_stereoMode = "mono";
    }
    else
    {
      m_multiview = true;
      m_stereoMode = hints.stereo_mode;
    }
  }

  // No hwaccel decodes the dependent layer of a multiview stream, so do not offer
  // the decoder a hardware device to attach one to.
  const AVCodecHWConfig* pConfig = m_multiview ? nullptr : FindHWConfig(pCodec);
  if (pConfig && (pConfig->methods & AV_CODEC_HW_CONFIG_METHOD_HW_DEVICE_CTX))
  {
    const char* type = av_hwdevice_get_type_name(pConfig->device_type);
    const char* device = nullptr;

    if (pConfig->device_type == AV_HWDEVICE_TYPE_DRM)
    {
      if (getenv("KODI_RENDER_NODE"))
        device = getenv("KODI_RENDER_NODE");

#if defined(HAVE_GBM)
      auto winSystem =
          dynamic_cast<KODI::WINDOWING::GBM::CWinSystemGbm*>(CServiceBroker::GetWinSystem());

      if (winSystem)
      {
        auto drm = winSystem->GetDrm();

        if (!drm)
          return false;

        if (!device)
          device = drm->GetRenderDevicePath();
      }
#endif

      //! @todo: fix with proper device when dma-hints wayland protocol works
      if (!device)
        device = "/dev/dri/renderD128";
    }

    CLog::Log(LOGDEBUG,
              "CDVDVideoCodecDRMPRIME::{} - creating {} hwdevice context using device: {}",
              __FUNCTION__, type ? type : "unknown", device ? device : "(null)");

    if (av_hwdevice_ctx_create(&m_pCodecContext->hw_device_ctx, pConfig->device_type,
                               device, nullptr, 0) < 0)
    {
      CLog::Log(
          LOGERROR,
          "CDVDVideoCodecDRMPRIME::{} - unable to create {} hwdevice context using device: {}",
          __FUNCTION__, type ? type : "unknown", device ? device : "(null)");
      avcodec_free_context(&m_pCodecContext);
      return false;
    }
  }

  m_pCodecContext->opaque = static_cast<void*>(this);
  m_pCodecContext->get_format = GetFormat;
  m_pCodecContext->get_buffer2 = GetBuffer;
  m_pCodecContext->codec_tag = hints.codec_tag;
  m_pCodecContext->coded_width = hints.width;
  m_pCodecContext->coded_height = hints.height;
  m_pCodecContext->bits_per_coded_sample = hints.bitsperpixel;
  m_pCodecContext->time_base.num = 1;
  m_pCodecContext->time_base.den = DVD_TIME_BASE;
  m_pCodecContext->thread_count = CServiceBroker::GetCPUInfo()->GetCPUCount();

  if (hints.extradata)
  {
    m_pCodecContext->extradata =
        static_cast<uint8_t*>(av_mallocz(hints.extradata.GetSize() + AV_INPUT_BUFFER_PADDING_SIZE));
    if (m_pCodecContext->extradata)
    {
      m_pCodecContext->extradata_size = hints.extradata.GetSize();
      memcpy(m_pCodecContext->extradata, hints.extradata.GetData(), hints.extradata.GetSize());
    }
  }

  for (auto&& option : options.m_keys)
    av_opt_set(m_pCodecContext, option.m_name.c_str(), option.m_value.c_str(), 0);

  // this requests v4l2 buffers are allocated through cache. It will work if this is not supported,
  // but subsequent operations like deinterlace may be less efficient
  av_opt_set(m_pCodecContext->priv_data, "dmabuf_alloc", "cma", 0);

  if (avcodec_open2(m_pCodecContext, pCodec, nullptr) < 0)
  {
    CLog::Log(LOGINFO, "CDVDVideoCodecDRMPRIME::{} - unable to open codec", __FUNCTION__);
    avcodec_free_context(&m_pCodecContext);
    if (hints.codecOptions & CODEC_FORCE_SOFTWARE)
      return false;

    hints.codecOptions |= CODEC_FORCE_SOFTWARE;
    return Open(hints, options);
  }

  UpdateProcessInfo(m_pCodecContext, AV_PIX_FMT_NONE);
  m_processInfo.SetVideoInterlaced(false);
  m_processInfo.SetVideoDAR(hints.aspect);
  m_processInfo.SetVideoDeintMethod("none");

  m_checkedDeinterlace = false;

  return true;
}

void CDVDVideoCodecDRMPRIME::UpdateProcessInfo(struct AVCodecContext* avctx,
                                               const enum AVPixelFormat pix_fmt)
{
  m_reportedPixelFormat = pix_fmt;
  const char* pixFmtName = av_get_pix_fmt_name(pix_fmt);
  m_processInfo.SetVideoPixelFormat(pixFmtName ? pixFmtName : "");

  if (avctx->codec && avctx->codec->name)
    m_name = std::string("ff-") + avctx->codec->name;
  else
    m_name = "ffmpeg";

  m_processInfo.SetVideoDecoderName(m_name + "-drm_prime", pix_fmt == AV_PIX_FMT_DRM_PRIME);
}

bool CDVDVideoCodecDRMPRIME::AddData(const DemuxPacket& packet)
{
  if (!m_pCodecContext)
    return true;

  if (!packet.pData)
    return true;

  AVPacket* avpkt = av_packet_alloc();
  if (!avpkt)
  {
    CLog::Log(LOGERROR, "CDVDVideoCodecDRMPRIME::{} - av_packet_alloc failed: {}", __FUNCTION__,
              strerror(errno));
    return false;
  }

  avpkt->data = packet.pData;
  avpkt->size = packet.iSize;
  avpkt->dts = (packet.dts == DVD_NOPTS_VALUE)
                   ? AV_NOPTS_VALUE
                   : static_cast<int64_t>(packet.dts / DVD_TIME_BASE * AV_TIME_BASE);
  avpkt->pts = (packet.pts == DVD_NOPTS_VALUE)
                   ? AV_NOPTS_VALUE
                   : static_cast<int64_t>(packet.pts / DVD_TIME_BASE * AV_TIME_BASE);
  avpkt->side_data = static_cast<AVPacketSideData*>(packet.pSideData);
  avpkt->side_data_elems = packet.iSideDataElems;

  int ret = avcodec_send_packet(m_pCodecContext, avpkt);

  //! @todo: properly handle avpkt side_data. this works around our improper use of the side_data
  // as we pass pointers to ffmpeg allocated memory for the side_data. we should really be allocating
  // and storing our own AVPacket. This will require some extensive changes.
  av_buffer_unref(&avpkt->buf);
  av_free(avpkt);

  if (ret == AVERROR(EAGAIN))
    return false;
  else if (ret)
  {
    char err[AV_ERROR_MAX_STRING_SIZE] = {};
    av_strerror(ret, err, AV_ERROR_MAX_STRING_SIZE);
    CLog::Log(LOGERROR, "CDVDVideoCodecDRMPRIME::{} - send packet failed: {} ({})", __FUNCTION__,
              err, ret);
    if (ret != AVERROR_EOF && ret != AVERROR_INVALIDDATA)
      return false;
  }

  m_iLastKeyframe++;
  if (m_iLastKeyframe > 300)
    m_iLastKeyframe = 300;

  m_startedInput = true;

  return true;
}

void CDVDVideoCodecDRMPRIME::Reset()
{
  if (!m_pCodecContext)
    return;

  m_started = false;
  m_startedInput = false;
  m_iLastKeyframe = m_pCodecContext->has_b_frames;
  m_dropCtrl.Reset(false);
  m_decoderPts = DVD_NOPTS_VALUE;
  m_droppedFrames = 0;

  Drain();
  m_filters.clear();
  m_multiviewPairer.Reset();
  FilterClose();

  do
  {
    int ret = avcodec_receive_frame(m_pCodecContext, m_pFrame);
    if (ret == AVERROR_EOF)
      break;
    else if (ret)
    {
      char err[AV_ERROR_MAX_STRING_SIZE] = {};
      av_strerror(ret, err, AV_ERROR_MAX_STRING_SIZE);
      CLog::Log(LOGERROR, "CDVDVideoCodecDRMPRIME::{} - receive frame failed: {} ({})",
                __FUNCTION__, err, ret);
      break;
    }
    else
      av_frame_unref(m_pFrame);
  } while (true);

  CLog::Log(LOGDEBUG, "CDVDVideoCodecDRMPRIME::{} - flush buffers", __FUNCTION__);
  avcodec_flush_buffers(m_pCodecContext);
}

void CDVDVideoCodecDRMPRIME::Drain()
{
  AVPacket* avpkt = av_packet_alloc();
  if (!avpkt)
  {
    CLog::Log(LOGERROR, "CDVDVideoCodecDRMPRIME::{} - av_packet_alloc failed: {}", __FUNCTION__,
              strerror(errno));
    return;
  }

  avpkt->data = nullptr;
  avpkt->size = 0;

  int ret = avcodec_send_packet(m_pCodecContext, avpkt);
  if (ret && ret != AVERROR_EOF)
  {
    char err[AV_ERROR_MAX_STRING_SIZE] = {};
    av_strerror(ret, err, AV_ERROR_MAX_STRING_SIZE);
    CLog::Log(LOGERROR, "CDVDVideoCodecDRMPRIME::{} - send packet failed: {} ({})", __FUNCTION__,
              err, ret);
  }

  av_packet_free(&avpkt);
}

bool CDVDVideoCodecDRMPRIME::SetPictureParams(VideoPicture* pVideoPicture, AVFrame* dependentView)
{
  // ffmpeg's v4l2m2m resizes without re-invoking our GetFormat callback; republish from the frames.
  // Here rather than in GetPicture() so that filter graph output is covered too, which reaches
  // this from its own return path and is a different size again once the graph packs two views.
  int piWidth, piHeight;
  m_processInfo.GetVideoDimensions(piWidth, piHeight);
  if (m_pFrame->width != piWidth || m_pFrame->height != piHeight)
    m_processInfo.SetVideoDimensions(m_pFrame->width, m_pFrame->height);

  pVideoPicture->iWidth = m_pFrame->width;
  pVideoPicture->iHeight = m_pFrame->height;

  double aspect_ratio = 0;
  AVRational pixel_aspect = m_pFrame->sample_aspect_ratio;
  if (pixel_aspect.num)
    aspect_ratio = av_q2d(pixel_aspect) * pVideoPicture->iWidth / pVideoPicture->iHeight;

  if (aspect_ratio <= 0.0)
    aspect_ratio =
        static_cast<double>(pVideoPicture->iWidth) / static_cast<double>(pVideoPicture->iHeight);

  if (m_DAR != aspect_ratio)
  {
    m_DAR = aspect_ratio;
    m_processInfo.SetVideoDAR(static_cast<float>(m_DAR));
  }

  pVideoPicture->iDisplayWidth = static_cast<int>(lrint(pVideoPicture->iHeight * aspect_ratio));
  pVideoPicture->iDisplayHeight = pVideoPicture->iHeight;
  if (pVideoPicture->iDisplayWidth > pVideoPicture->iWidth)
  {
    pVideoPicture->iDisplayWidth = pVideoPicture->iWidth;
    pVideoPicture->iDisplayHeight = static_cast<int>(lrint(pVideoPicture->iWidth / aspect_ratio));
  }

  pVideoPicture->color_range =
      m_pFrame->color_range == AVCOL_RANGE_JPEG || m_pFrame->format == AV_PIX_FMT_YUVJ420P ||
      m_pFrame->format == AV_PIX_FMT_YUVJ422P || m_pFrame->format == AV_PIX_FMT_YUVJ444P ||
      m_hints.colorRange == AVCOL_RANGE_JPEG;
  pVideoPicture->color_primaries = m_pFrame->color_primaries == AVCOL_PRI_UNSPECIFIED
                                       ? m_hints.colorPrimaries
                                       : m_pFrame->color_primaries;
  pVideoPicture->color_transfer = m_pFrame->color_trc == AVCOL_TRC_UNSPECIFIED
                                      ? m_hints.colorTransferCharacteristic
                                      : m_pFrame->color_trc;
  pVideoPicture->color_space =
      m_pFrame->colorspace == AVCOL_SPC_UNSPECIFIED ? m_hints.colorSpace : m_pFrame->colorspace;
  pVideoPicture->chroma_position = m_pFrame->chroma_location;

  pVideoPicture->colorBits = 8;
  const AVPixFmtDescriptor* desc = av_pix_fmt_desc_get(m_pCodecContext->sw_pix_fmt);
  // a stream with a bit depth may be 8 bit in a 10 bit profile, only go by its profile without one
  const auto hasProfile = [this](int profile)
  {
    return m_pCodecContext->profile == profile ||
           (m_hints.bitdepth == 0 && m_hints.profile == profile);
  };
  if (desc && !(desc->flags & AV_PIX_FMT_FLAG_HWACCEL))
    pVideoPicture->colorBits = desc->comp[0].depth;
  // some decoders (e.g. rkmpp) don't name the software format, go by the stream then
  else if (m_hints.bitdepth > 8)
    pVideoPicture->colorBits = m_hints.bitdepth;
  // streams without a bit depth, e.g. from PVR add-ons, may still have a profile
  else if ((m_pCodecContext->codec_id == AV_CODEC_ID_HEVC && hasProfile(AV_PROFILE_HEVC_MAIN_10)) ||
           (m_pCodecContext->codec_id == AV_CODEC_ID_H264 &&
            (hasProfile(AV_PROFILE_H264_HIGH_10) || hasProfile(AV_PROFILE_H264_HIGH_10_INTRA))) ||
           (m_pCodecContext->codec_id == AV_CODEC_ID_VP9 && hasProfile(AV_PROFILE_VP9_2)))
    pVideoPicture->colorBits = 10;

  pVideoPicture->hdrType = m_hints.hdrType;
  pVideoPicture->hdrTypeAlt = StreamHdrType::HDR_TYPE_NONE;

  if (pVideoPicture->hdrType == StreamHdrType::HDR_TYPE_HDR10 ||
      pVideoPicture->hdrType == StreamHdrType::HDR_TYPE_DOLBYVISION)
  {
    if (!m_hdr10Plus && av_frame_get_side_data(m_pFrame, AV_FRAME_DATA_DYNAMIC_HDR_PLUS))
      m_hdr10Plus = true;

    if (m_hdr10Plus)
    {
      if (pVideoPicture->hdrType == StreamHdrType::HDR_TYPE_HDR10)
        pVideoPicture->hdrType = StreamHdrType::HDR_TYPE_HDR10PLUS;
      else
        pVideoPicture->hdrTypeAlt = StreamHdrType::HDR_TYPE_HDR10PLUS;
    }
  }

  pVideoPicture->hasDisplayMetadata = false;
  AVFrameSideData* sd = av_frame_get_side_data(m_pFrame, AV_FRAME_DATA_MASTERING_DISPLAY_METADATA);
  if (sd)
  {
    pVideoPicture->displayMetadata = *reinterpret_cast<AVMasteringDisplayMetadata*>(sd->data);
    pVideoPicture->hasDisplayMetadata = true;
  }
  else if (m_hints.masteringMetadata)
  {
    pVideoPicture->displayMetadata = *m_hints.masteringMetadata.get();
    pVideoPicture->hasDisplayMetadata = true;
  }

  pVideoPicture->hasLightMetadata = false;
  sd = av_frame_get_side_data(m_pFrame, AV_FRAME_DATA_CONTENT_LIGHT_LEVEL);
  if (sd)
  {
    pVideoPicture->lightMetadata = *reinterpret_cast<AVContentLightMetadata*>(sd->data);
    pVideoPicture->hasLightMetadata = true;
  }
  else if (m_hints.contentLightMetadata)
  {
    pVideoPicture->lightMetadata = *m_hints.contentLightMetadata.get();
    pVideoPicture->hasLightMetadata = true;
  }

  // Assigned every frame, and empty unless the decoder is decoding both views: the
  // picture is reused from one frame to the next, and CVideoPlayerVideo falls back to
  // the stream's hint on what it finds here each frame, as it does for
  // CDVDVideoCodecFFmpeg, so nothing may be left over from the frame before.
  pVideoPicture->stereoMode = m_stereoMode;

  pVideoPicture->iRepeatPicture = 0;
  pVideoPicture->iFlags = 0;
  pVideoPicture->iFlags |= m_pFrame->flags & AV_FRAME_FLAG_INTERLACED ? DVP_FLAG_INTERLACED : 0;
  pVideoPicture->iFlags |=
      m_pFrame->flags & AV_FRAME_FLAG_TOP_FIELD_FIRST ? DVP_FLAG_TOP_FIELD_FIRST : 0;
  pVideoPicture->iFlags |= m_pFrame->data[0] ? 0 : DVP_FLAG_DROPPED;

  if (m_codecControlFlags & DVD_CODEC_CTRL_DROP)
  {
    pVideoPicture->iFlags |= DVP_FLAG_DROPPED;
  }

  int64_t pts = m_pFrame->best_effort_timestamp;
  pVideoPicture->pts = (pts == AV_NOPTS_VALUE)
                           ? DVD_NOPTS_VALUE
                           : static_cast<double>(pts) * DVD_TIME_BASE / AV_TIME_BASE;
  pVideoPicture->dts = DVD_NOPTS_VALUE;

  if (pVideoPicture->pts != DVD_NOPTS_VALUE)
    m_decoderPts = pVideoPicture->pts;

  if (pVideoPicture->videoBuffer)
  {
    pVideoPicture->videoBuffer->Release();
    pVideoPicture->videoBuffer = nullptr;
  }
  if (pVideoPicture->videoBuffer2)
  {
    pVideoPicture->videoBuffer2->Release();
    pVideoPicture->videoBuffer2 = nullptr;
  }

  // Before the buffers are made: each caches a copy of the picture, and this is how a
  // holder of that copy alone knows the picture had a second view.
  pVideoPicture->separateViews = dependentView != nullptr;

  pVideoPicture->videoBuffer = BufferFromFrame(m_pFrame, *pVideoPicture);
  if (dependentView)
    pVideoPicture->videoBuffer2 = BufferFromFrame(dependentView, *pVideoPicture);

  if (!pVideoPicture->videoBuffer || (dependentView && !pVideoPicture->videoBuffer2))
  {
    CLog::Log(LOGERROR, "CDVDVideoCodecDRMPRIME::{} - videoBuffer:nullptr format:{}", __FUNCTION__,
              m_pFrame->format == AV_PIX_FMT_NONE ? "AV_PIX_FMT_NONE" : av_get_pix_fmt_name(static_cast<AVPixelFormat>(m_pFrame->format)));
    av_frame_unref(m_pFrame);
    if (dependentView)
      av_frame_unref(dependentView);
    return false;
  }

  return true;
}

CVideoBuffer* CDVDVideoCodecDRMPRIME::BufferFromFrame(AVFrame* frame, const VideoPicture& picture)
{
  if (frame->format == AV_PIX_FMT_DRM_PRIME)
  {
    CVideoBufferDRMPRIMEFFmpeg* buffer = m_hwVideoBufferPool->Get();
    buffer->SetPictureParams(picture);
    buffer->SetRef(frame);
    return buffer;
  }

  if (IsSupportedSwFormat(static_cast<AVPixelFormat>(frame->format)))
  {
    CVideoBufferDMA* buffer = static_cast<CVideoBufferDMA*>(av_buffer_get_opaque(frame->buf[0]));
    buffer->SetPictureParams(picture);
    buffer->Acquire();
    buffer->SyncEnd();
    buffer->SetDimensions(frame->width, frame->height);

    av_frame_unref(frame);
    return buffer;
  }

  return nullptr;
}

bool CDVDVideoCodecDRMPRIME::PictureFromViewPair(VideoPicture* pVideoPicture)
{
  // The leading view carries the picture's timing and metadata, so it takes the place
  // of the frame the decoder would otherwise have left here.
  av_frame_unref(m_pFrame);
  av_frame_move_ref(m_pFrame, m_pBaseViewFrame);

  return SetPictureParams(pVideoPicture, m_pDependentViewFrame);
}

void CDVDVideoCodecDRMPRIME::FilterTest()
{
  m_deintFilterName.clear();

  const bool hw = CServiceBroker::GetSettingsComponent()->GetSettings()->GetBool(
      SETTING_VIDEOPLAYER_ALLOWHWDEINTERLACE);

  if (hw && FilterOpen(DEINT_FILTER_HW, true))
    m_deintFilterName = DEINT_FILTER_HW;
  else if (FilterOpen(DEINT_FILTER_SW, true))
    m_deintFilterName = DEINT_FILTER_SW;

  CLog::Log(LOGDEBUG, "CDVDVideoCodecDRMPRIME::{} - deinterlacing filter: {}", __FUNCTION__,
            m_deintFilterName.empty() ? "none" : m_deintFilterName);
}

AVFrame *CDVDVideoCodecDRMPRIME::alloc_filter_frame(AVFilterContext * ctx, void * v, int w, int h)
{
  int result;
  CDVDVideoCodecDRMPRIME* me = static_cast<CDVDVideoCodecDRMPRIME*>(v);
  AVFrame *frame = av_frame_alloc();
  frame->width = w;
  frame->height = h;
  frame->format = AV_PIX_FMT_YUV420P;

  if ((result = CDVDVideoCodecDRMPRIME::GetBuffer(me->m_pCodecContext, frame, 0)) < 0)
  {
    CLog::Log(LOGERROR, "CDVDVideoCodecDRMPRIME::alloc_filter_frame - failed to GetBuffer ({})", result);
    av_frame_free(&frame);
    return nullptr;
  }
  return frame;
}

bool CDVDVideoCodecDRMPRIME::FilterOpen(const std::string& filters, bool test)
{
  AVPixelFormat pix_fmt = static_cast<AVPixelFormat>(m_pFrame->format);
  int result;

  // FilterTest() probes individual filters and wants a plain one-in one-out
  // graph, so the multiview stacking is only wired up for the real thing.
  const bool multiview = m_multiview && !test;

  // hstack works on the frame contents, so the hardware deinterlacer's
  // DRM_PRIME frames are of no use to it.
  if (!multiview && filters == DEINT_FILTER_HW && pix_fmt == AV_PIX_FMT_YUV420P)
    pix_fmt = AV_PIX_FMT_DRM_PRIME;

  if (filters == DEINT_FILTER_SW && pix_fmt == AV_PIX_FMT_DRM_PRIME)
     pix_fmt = AV_PIX_FMT_YUV420P;

  if (m_pFilterGraph)
    FilterClose();

  if (filters.empty() && !multiview)
    return true;

  // hstack copies frame contents, so an opaque hardware format is fatal. Any
  // other layout is fine: graph configuration inserts a conversion on each
  // input if hstack cannot take it directly.
  const AVPixFmtDescriptor* desc = av_pix_fmt_desc_get(pix_fmt);
  if (multiview && (!desc || (desc->flags & AV_PIX_FMT_FLAG_HWACCEL)))
  {
    CLog::Log(LOGERROR, "CDVDVideoCodecDRMPRIME::FilterOpen - cannot pack multiview views in {}",
              desc ? desc->name : "an unknown format");
    return false;
  }

  if (!(m_pFilterGraph = avfilter_graph_alloc()))
  {
    CLog::Log(LOGERROR, "CDVDVideoCodecDRMPRIME::FilterOpen - unable to alloc filter graph");
    return false;
  }

  AVBufferSrcParameters *par = av_buffersrc_parameters_alloc();
  if (!par)
  {
    CLog::Log(LOGERROR, "CDVDVideoCodecDRMPRIME::FilterOpen - unable to alloc buffersrc params");
    return false;
  }

  const AVFilter* srcFilter = avfilter_get_by_name("buffer");
  m_pFilterIn = avfilter_graph_alloc_filter(m_pFilterGraph, srcFilter, "in");
  if (!m_pFilterIn)
  {
    CLog::Log(LOGERROR, "CDVDVideoCodecDRMPRIME::FilterOpen - unable to alloc in buffer");
    av_freep(&par);
    return false;
  }

  par->format = pix_fmt;
  par->hw_frames_ctx = m_pFrame->hw_frames_ctx;
  par->time_base = m_pCodecContext->time_base;
  par->width = m_pFrame->width;
  par->height = m_pFrame->height;
  par->sample_aspect_ratio = m_pCodecContext->sample_aspect_ratio;
  // Deinterlacers derive their (doubled) output frame rate from the input link's
  // frame rate; leaving it unset makes the graph's rate metadata meaningless.
  par->frame_rate = m_pCodecContext->framerate;
  par->color_range = m_pCodecContext->color_range;
  par->color_space = m_pCodecContext->colorspace;

  if (pix_fmt == AV_PIX_FMT_DRM_PRIME && !m_pFrame->hw_frames_ctx)
  {
    if (av_hwdevice_ctx_create(&m_hw_device_ref, AV_HWDEVICE_TYPE_DRM, NULL, NULL, 0) < 0)
    {
      CLog::Log(LOGERROR, "CDVDVideoCodecDRMPRIME::FilterOpen - failed to create DRM device");
      av_freep(&par);
      return false;
    }
    m_hw_frames_ref = av_hwframe_ctx_alloc(m_hw_device_ref);
    if (!m_hw_frames_ref)
    {
      CLog::Log(LOGERROR, "CDVDVideoCodecDRMPRIME::FilterOpen - failed to allocate hwframe context");
      av_buffer_unref(&m_hw_device_ref);
      av_freep(&par);
      return false;
    }

    auto* frames_ctx = reinterpret_cast<AVHWFramesContext*>(m_hw_frames_ref->data);
    frames_ctx->format = AV_PIX_FMT_DRM_PRIME;
    frames_ctx->sw_format = static_cast<AVPixelFormat>(m_pFrame->format);
    frames_ctx->width = m_pFrame->width;
    frames_ctx->height = m_pFrame->height;

    if (av_hwframe_ctx_init(m_hw_frames_ref) < 0)
    {
      CLog::Log(LOGERROR, "CDVDVideoCodecDRMPRIME::FilterOpen - failed to init hwframe context");
      av_buffer_unref(&m_hw_frames_ref);
      av_buffer_unref(&m_hw_device_ref);
      av_freep(&par);
      return false;
    }
    par->hw_frames_ctx = m_hw_frames_ref;
  }

  result = av_buffersrc_parameters_set(m_pFilterIn, par);
  if (result < 0)
  {
    char err[AV_ERROR_MAX_STRING_SIZE] = {};
    av_strerror(result, err, AV_ERROR_MAX_STRING_SIZE);
    CLog::Log(LOGERROR,
              "CDVDVideoCodecDRMPRIME::FilterOpen - av_buffersrc_parameters_set:  {} ({})",
              err, result);
    av_freep(&par);
    FilterClose();
    return false;
  }

  // The second view arrives on its own source with the same parameters. hstack
  // pairs the two by pts, which is what the decoder gives both views of an
  // access unit, so the eyes cannot drift apart.
  if (multiview)
  {
    m_pFilterIn2 = avfilter_graph_alloc_filter(m_pFilterGraph, srcFilter, "in2");
    if (!m_pFilterIn2)
    {
      CLog::Log(LOGERROR, "CDVDVideoCodecDRMPRIME::FilterOpen - unable to alloc in2 buffer");
      av_freep(&par);
      FilterClose();
      return false;
    }

    result = av_buffersrc_parameters_set(m_pFilterIn2, par);
    if (result < 0)
    {
      char err[AV_ERROR_MAX_STRING_SIZE] = {};
      av_strerror(result, err, AV_ERROR_MAX_STRING_SIZE);
      CLog::Log(LOGERROR,
                "CDVDVideoCodecDRMPRIME::FilterOpen - av_buffersrc_parameters_set in2:  {} ({})",
                err, result);
      av_freep(&par);
      FilterClose();
      return false;
    }
  }
  av_freep(&par);

  result = avfilter_init_dict(m_pFilterIn, NULL);
  if (result < 0)
  {
    char err[AV_ERROR_MAX_STRING_SIZE] = {};
    av_strerror(result, err, AV_ERROR_MAX_STRING_SIZE);
    CLog::Log(LOGERROR,
              "CDVDVideoCodecDRMPRIME::FilterOpen - avfilter_init_dict: src: {} ({})",
              err, result);
    FilterClose();
    return false;
  }

  if (m_pFilterIn2)
  {
    result = avfilter_init_dict(m_pFilterIn2, NULL);
    if (result < 0)
    {
      char err[AV_ERROR_MAX_STRING_SIZE] = {};
      av_strerror(result, err, AV_ERROR_MAX_STRING_SIZE);
      CLog::Log(LOGERROR, "CDVDVideoCodecDRMPRIME::FilterOpen - avfilter_init_dict: src2: {} ({})",
                err, result);
      FilterClose();
      return false;
    }
  }

  const AVFilter* outFilter = avfilter_get_by_name("buffersink");
  m_pFilterOut = avfilter_graph_alloc_filter(m_pFilterGraph, outFilter, "out");
  if (!m_pFilterOut)
  {
    CLog::Log(LOGERROR, "CDVDVideoCodecDRMPRIME::FilterOpen - unable to alloc out buffer");
    FilterClose();
    return false;
  }

  enum AVPixelFormat pix_fmts[] = { AV_PIX_FMT_DRM_PRIME, AV_PIX_FMT_YUV420P, AV_PIX_FMT_NONE };
#if LIBAVFILTER_BUILD >= AV_VERSION_INT(10, 6, 100)
  result = av_opt_set_array(m_pFilterOut, "pixel_formats",
                            AV_OPT_SEARCH_CHILDREN | AV_OPT_ARRAY_REPLACE,
                            0, sizeof(pix_fmts)/sizeof(pix_fmts[0]) - 1,
                            AV_OPT_TYPE_PIXEL_FMT, pix_fmts);
#else
  result = av_opt_set_int_list(m_pFilterOut, "pix_fmts", &pix_fmts[0],
                               AV_PIX_FMT_NONE, AV_OPT_SEARCH_CHILDREN);
#endif
  if (result < 0)
  {
    CLog::Log(LOGERROR, "CDVDVideoCodecDRMPRIME::FilterOpen - failed setting pix formats ({})",
              result);
    FilterClose();
    return false;
  }

  result = avfilter_init_dict(m_pFilterOut, NULL);
  if (result < 0)
  {
    char err[AV_ERROR_MAX_STRING_SIZE] = {};
    av_strerror(result, err, AV_ERROR_MAX_STRING_SIZE);
    CLog::Log(LOGERROR,
              "CDVDVideoCodecDRMPRIME::FilterOpen - avfilter_init_dict: out: {} ({})",
              err, result);
    FilterClose();
    return false;
  }

  if ((result = av_buffersink_set_alloc_video_frame(m_pFilterOut, alloc_filter_frame, static_cast<void*>(this))) < 0)
  {
    CLog::Log(LOGERROR, "CDVDVideoCodecDRMPRIME::FilterOpen - av_buffersink_set_alloc_video_frame = {}", result);
    FilterClose();
    return false;
  }
  AVFilterInOut* outputs = avfilter_inout_alloc();
  AVFilterInOut* inputs  = avfilter_inout_alloc();

  outputs->name = av_strdup("in");
  outputs->filter_ctx = m_pFilterIn;
  outputs->pad_idx = 0;
  outputs->next = nullptr;

  inputs->name = av_strdup("out");
  inputs->filter_ctx = m_pFilterOut;
  inputs->pad_idx = 0;
  inputs->next = nullptr;

  std::string graphDesc = filters;
  if (multiview)
  {
    AVFilterInOut* outputs2 = avfilter_inout_alloc();
    outputs2->name = av_strdup("in2");
    outputs2->filter_ctx = m_pFilterIn2;
    outputs2->pad_idx = 0;
    outputs2->next = nullptr;
    outputs->next = outputs2;

    graphDesc = "[in][in2]hstack=inputs=2";
    if (!filters.empty())
      graphDesc += "," + filters;
  }

  result = avfilter_graph_parse_ptr(m_pFilterGraph, graphDesc.c_str(), &inputs, &outputs, NULL);
  avfilter_inout_free(&outputs);
  avfilter_inout_free(&inputs);

  if (result < 0)
  {
    CLog::Log(test ? LOGDEBUG : LOGERROR,
              "CDVDVideoCodecDRMPRIME::FilterOpen - avfilter_graph_parse");
    FilterClose();
    return false;
  }

  if ((result = avfilter_graph_config(m_pFilterGraph,  nullptr)) < 0)
  {
    char err[AV_ERROR_MAX_STRING_SIZE] = {};
    av_strerror(result, err, AV_ERROR_MAX_STRING_SIZE);
    CLog::Log(test ? LOGDEBUG : LOGERROR,
              "CDVDVideoCodecDRMPRIME::FilterOpen - avfilter_graph_config:  {} ({})", err, result);
    FilterClose();
    return false;
  }

  if (test)
  {
    FilterClose();
    return true;
  }

  if (CServiceBroker::GetLogging().CanLogComponent(LOGVIDEO))
  {
    char* graphDump = avfilter_graph_dump(m_pFilterGraph, nullptr);
    if (graphDump)
    {
      CLog::Log(LOGDEBUG, "CDVDVideoCodecDRMPRIME::FilterOpen - Final filter graph:\n{}",
                graphDump);
      av_freep(&graphDump);
    }
  }

  return true;
}

void CDVDVideoCodecDRMPRIME::FilterClose()
{
  if (m_pFilterGraph)
  {
    m_processInfo.SetVideoDeintMethod("none");

    // The held frame was decoded for the packing graph that is going away. Test
    // graphs never pack, so they must not take it.
    if (m_pFilterIn2)
      m_multiviewPairer.DropHeldFrame();

    CLog::Log(LOGDEBUG, LOGVIDEO, "CDVDVideoCodecDRMPRIME::FilterClose - Freeing filter graph");
    avfilter_graph_free(&m_pFilterGraph);

    // Disposed by above code
    m_pFilterIn = nullptr;
    m_pFilterIn2 = nullptr;
    m_pFilterOut = nullptr;
    m_pFilterGraph = nullptr;
    av_buffer_unref(&m_hw_frames_ref);
    av_buffer_unref(&m_hw_device_ref);
  }
}

CDVDVideoCodec::VCReturn CDVDVideoCodecDRMPRIME::ProcessFilterIn()
{
  // sw decoded buffers submitted to hw decoder need cache flush and for descriptor to be set
  if (m_pFrame->format != AV_PIX_FMT_DRM_PRIME && m_pFilterGraph && m_pFilterIn->outputs[0]->format == AV_PIX_FMT_DRM_PRIME)
  {
    CVideoBufferDMA* buffer = static_cast<CVideoBufferDMA*>(av_buffer_get_opaque(m_pFrame->buf[0]));
    buffer->SetDimensions(m_pFrame->width, m_pFrame->height);
    buffer->SyncEnd();
    auto descriptor = buffer->GetDescriptor();
    m_pFrame->data[0] = reinterpret_cast<uint8_t*>(descriptor);
    m_pFrame->format = AV_PIX_FMT_DRM_PRIME;
  }
  // hw decoded buffers submitted to sw decoder need mapping of planes for cpu to access
  else if (m_pFrame->format == AV_PIX_FMT_DRM_PRIME && m_pFilterGraph && m_pFilterIn->outputs[0]->format == AV_PIX_FMT_YUV420P)
  {
    AVFrame *frame = av_frame_alloc();
    frame->width = m_pFrame->width;
    frame->height = m_pFrame->height;
    frame->format = AV_PIX_FMT_YUV420P;
    int ret = av_hwframe_map(frame, m_pFrame, (int)AV_HWFRAME_MAP_READ);
    if (ret < 0)
    {
      char err[AV_ERROR_MAX_STRING_SIZE] = {};
      av_strerror(ret, err, AV_ERROR_MAX_STRING_SIZE);
      CLog::Log(LOGERROR, "CDVDVideoCodecDRMPRIME::{} - av_hwframe_map failed: {} ({})",
                __FUNCTION__, err, ret);
      av_frame_free(&frame);
      return VC_ERROR;
    }
    av_frame_unref(m_pFrame);
    av_frame_move_ref(m_pFrame, frame);
  }

  // A packing graph is fed a pair at a time: it emits nothing until both of its inputs
  // have a frame, so a lone view would wedge it.
  int ret = 0;
  if (m_pFilterIn2)
  {
    if (m_multiviewPairer.AddFrame(m_pFrame, m_stereoMode, m_pBaseViewFrame,
                                   m_pDependentViewFrame))
      ret = FeedMultiviewPair(m_pFilterIn, m_pFilterIn2, m_pBaseViewFrame,
                              m_pDependentViewFrame);
  }
  else
    ret = av_buffersrc_add_frame(m_pFilterIn, m_pFrame);

  if (ret < 0)
  {
    char err[AV_ERROR_MAX_STRING_SIZE] = {};
    av_strerror(ret, err, AV_ERROR_MAX_STRING_SIZE);
    CLog::Log(LOGERROR, "CDVDVideoCodecDRMPRIME::{} - buffersrc add frame failed: {} ({})",
              __FUNCTION__, err, ret);
    return VC_ERROR;
  }

  return ProcessFilterOut();
}

CDVDVideoCodec::VCReturn CDVDVideoCodecDRMPRIME::ProcessFilterOut()
{
  int ret = av_buffersink_get_frame(m_pFilterOut, m_pFilterFrame);
  if (ret == AVERROR(EAGAIN) || ret == AVERROR_EOF)
    return VC_BUFFER;
  else if (ret)
  {
    char err[AV_ERROR_MAX_STRING_SIZE] = {};
    av_strerror(ret, err, AV_ERROR_MAX_STRING_SIZE);
    CLog::Log(LOGERROR, "CDVDVideoCodecDRMPRIME::{} - buffersink get frame failed: {} ({})",
              __FUNCTION__, err, ret);
    return VC_ERROR;
  }

  // Fix up the timestamps of a filtered frame.
  //
  // The filter graph may use a different time base than the decoder: bwdif and
  // yadif are configured here in send_field mode ("=1:-1:1"), which emits one
  // frame per field and halves the output time base, expressing pts in that
  // halved base. Rescale back to the codec time base.
  //
  // best_effort_timestamp is a decoder-only field that filters do not maintain.
  // av_frame_copy_props() carries the source frame's value over unchanged, so
  // both fields deinterlaced from one input frame report the same timestamp.
  // GetPicture() reads best_effort_timestamp, so the frame duration then
  // alternates between zero and a whole frame, which defeats
  // CVideoPlayerVideo::CalcFrameRate() - it cannot resolve a pattern, gives up
  // and leaves the frame rate unknown (reported as 0). Refresh it from pts.
  const AVRational filterTimeBase = av_buffersink_get_time_base(m_pFilterOut);
  if (m_pFilterFrame->pts != AV_NOPTS_VALUE)
  {
    if (filterTimeBase.num > 0 && filterTimeBase.den > 0 &&
        (filterTimeBase.num != m_pCodecContext->time_base.num ||
         filterTimeBase.den != m_pCodecContext->time_base.den))
    {
      m_pFilterFrame->pts =
          av_rescale_q(m_pFilterFrame->pts, filterTimeBase, m_pCodecContext->time_base);
    }

    m_pFilterFrame->best_effort_timestamp = m_pFilterFrame->pts;
  }

  av_frame_unref(m_pFrame);
  av_frame_move_ref(m_pFrame, m_pFilterFrame);

  return VC_PICTURE;
}

std::string CDVDVideoCodecDRMPRIME::GetFilterChain(bool interlaced)
{
  // ask codec to do deinterlacing if possible
  EINTERLACEMETHOD mInt = m_processInfo.GetVideoSettings().m_InterlaceMethod;
  std::string filterChain;

  if (!m_processInfo.Supports(mInt))
    mInt = m_processInfo.GetFallbackDeintMethod();

  // avoid disabling deinterlace graph for occasional progressive frames - they will be copied by deinterlace
  if (!m_filters.empty())
    interlaced = true;

  if (mInt != VS_INTERLACEMETHOD_NONE && interlaced && !m_deintFilterName.empty())
    filterChain += m_deintFilterName;

  return filterChain;
}

CDVDVideoCodec::VCReturn CDVDVideoCodecDRMPRIME::GetPicture(VideoPicture* pVideoPicture)
{
  if (!m_startedInput)
    return VC_BUFFER;

  if (m_codecControlFlags & DVD_CODEC_CTRL_DRAIN)
    Drain();

  if (m_pFilterGraph)
  {
    auto ret = ProcessFilterOut();
    if (ret == VC_PICTURE)
    {
      if (!SetPictureParams(pVideoPicture))
        return VC_ERROR;
      return VC_PICTURE;
    }
    else if (ret != VC_BUFFER)
    {
      return ret;
    }
  }

  int ret = avcodec_receive_frame(m_pCodecContext, m_pFrame);
  if (ret == AVERROR(EAGAIN))
    return VC_BUFFER;
  else if (ret == AVERROR_EOF)
  {
    // Nothing is coming to partner the frame the pairer is holding back, so it becomes
    // its own partner - a picture of its own here, a pair for the graph there.
    if (m_multiviewPairer.FlushHeldFrame(m_pBaseViewFrame, m_pDependentViewFrame))
    {
      if (!m_pFilterIn2)
        return PictureFromViewPair(pVideoPicture) ? VC_PICTURE : VC_ERROR;

      FeedMultiviewPair(m_pFilterIn, m_pFilterIn2, m_pBaseViewFrame, m_pDependentViewFrame);
      return VC_NONE;
    }

    if (m_codecControlFlags & DVD_CODEC_CTRL_DRAIN)
    {
      // deinterlace filters hold back the last frame (e.g. a DVD still) until told no more follow
      if (m_pFilterGraph)
      {
        av_buffersrc_add_frame(m_pFilterIn, nullptr);
        if (ProcessFilterOut() == VC_PICTURE)
        {
          if (!SetPictureParams(pVideoPicture))
            return VC_ERROR;
          return VC_PICTURE;
        }
        m_filters.clear();
        FilterClose();
      }

      CLog::Log(LOGDEBUG, "CDVDVideoCodecDRMPRIME::{} - flush buffers", __FUNCTION__);
      avcodec_flush_buffers(m_pCodecContext);
      SetCodecControl(m_codecControlFlags & ~DVD_CODEC_CTRL_DRAIN);
    }
    return VC_EOF;
  }
  else if (ret)
  {
    char err[AV_ERROR_MAX_STRING_SIZE] = {};
    av_strerror(ret, err, AV_ERROR_MAX_STRING_SIZE);
    CLog::Log(LOGERROR, "CDVDVideoCodecDRMPRIME::{} - receive frame failed: {} ({})",
              __FUNCTION__, err, ret);
    return VC_ERROR;
  }

  const auto pixelFormat = static_cast<AVPixelFormat>(m_pFrame->format);
  if (pixelFormat != m_reportedPixelFormat)
    UpdateProcessInfo(m_pCodecContext, pixelFormat);

  if (m_pCodecContext->has_b_frames + 2 > m_iLastKeyframe)
    m_iLastKeyframe = m_pCodecContext->has_b_frames + 2;

  int64_t framePTS = m_pFrame->best_effort_timestamp;

  // The second view of a multiview access unit repeats the first one's pts and is not a
  // picture of its own, so it takes no part in measuring or counting them.
  if (m_dropCtrl.IsNewPicture(framePTS))
  {
    const bool dropping = m_pCodecContext->skip_frame > AVDISCARD_DEFAULT;
    if (dropping)
      m_droppedFrames += m_dropCtrl.CountMissed(framePTS);

    m_dropCtrl.Process(framePTS, dropping);
  }

  // v4l2m2m decoders report neither key frames nor picture types
  if ((m_pFrame->flags & AV_FRAME_FLAG_KEY) != 0 || m_pFrame->pict_type == AV_PICTURE_TYPE_NONE)
  {
    m_started = true;
    m_iLastKeyframe = m_pCodecContext->has_b_frames + 2;
  }
  // these decoders only output pictures with valid references, which may never include a keyframe
  else if (!m_started && (m_pCodecContext->codec_id == AV_CODEC_ID_H264 ||
                          m_pCodecContext->codec_id == AV_CODEC_ID_AV1))
  {
    m_started = true;
    m_iLastKeyframe = m_pCodecContext->has_b_frames + 2;
  }

  if (!m_started)
  {
    int frames = 300;
    if (m_dropCtrl.m_state == CDropControl::VALID)
      frames = std::min(frames, static_cast<int>(6000000 / m_dropCtrl.m_diffPTS));
    if (m_iLastKeyframe >= frames && m_pFrame->pict_type == AV_PICTURE_TYPE_I)
    {
      m_started = true;
    }
    else
    {
      av_frame_unref(m_pFrame);
      return VC_BUFFER;
    }
  }

  AVPixelFormat pix_fmt = static_cast<AVPixelFormat>(m_pFrame->format);
  const bool interlaced = (m_pFrame->flags & AV_FRAME_FLAG_INTERLACED) != 0;
  if (interlaced && !m_checkedDeinterlace)
  {
    FilterTest();

    if (!m_deintFilterName.empty())
    {
      std::list<EINTERLACEMETHOD> methods;
      methods.push_back(EINTERLACEMETHOD::VS_INTERLACEMETHOD_DEINTERLACE);
      m_processInfo.UpdateDeinterlacingMethods(methods);
      m_processInfo.SetDeinterlacingMethodDefault(EINTERLACEMETHOD::VS_INTERLACEMETHOD_DEINTERLACE);
    }
    m_checkedDeinterlace = true;
  }

  if (!m_processInfo.GetVideoInterlaced() && interlaced)
    m_processInfo.SetVideoInterlaced(true);

  std::string filterChain = GetFilterChain(interlaced);

  const bool isHw = IsSupportedHwFormat(pix_fmt);
  // we need to scale if the buffer isn't in DRM_PRIME format
  const bool needsScale = !isHw && !IsSupportedSwFormat(pix_fmt);
  // we need to copy if the buffer wasn't allocated by us
  const bool needsCopy =
      !isHw && !needsScale && !(m_pCodecContext->codec->capabilities & AV_CODEC_CAP_DR1);

  // the software deinterlacer converts and copies as well, the hardware one takes only our buffers
  if (needsScale && filterChain.empty())
    filterChain = "scale";
  else if (needsCopy && (filterChain.empty() || filterChain == DEINT_FILTER_HW))
    filterChain = "copy";

  // A filtered multiview stream has to be packed: the chain is one graph, and running
  // the views through it separately would need two. Unfiltered, they go to the renderer
  // as they are.
  if (!filterChain.empty())
  {
    bool reopenFilter = false;
    if (m_filters != filterChain || (m_multiview && !m_pFilterGraph))
      reopenFilter = true;

    if (m_pFilterGraph &&
        (m_pFilterIn->outputs[0]->w != m_pFrame->width ||
         m_pFilterIn->outputs[0]->h != m_pFrame->height))
      reopenFilter = true;

    if (reopenFilter)
    {
      m_filters = filterChain;

      if (FilterOpen(filterChain, false))
        m_processInfo.SetVideoDeintMethod(m_filters);
      else
      {
        FilterClose();

        // Without the graph the views cannot be packed, so stop claiming a
        // layout that is not there rather than have the renderer crop half of
        // a single view. The base view plays on as 2D.
        if (m_multiview)
        {
          CLog::Log(LOGERROR,
                    "CDVDVideoCodecDRMPRIME::{} - no multiview filter graph, falling "
                    "back to the base view",
                    __FUNCTION__);
          m_multiview = false;
          m_stereoMode = "mono";
        }
      }
    }

    if (m_pFilterGraph)
    {
      const auto ret = ProcessFilterIn();
      if (ret != VC_PICTURE)
        return ret == VC_ERROR ? VC_ERROR : VC_NONE;
    }
    else if (needsScale || needsCopy)
    {
      av_frame_unref(m_pFrame);
      return VC_ERROR;
    }
  }
  else
  {
    m_filters.clear();
    FilterClose();

    if (m_multiview)
    {
      // The pairer holds a frame back until the frame after it says whether a dependent
      // view is coming, so a picture is only owed once a pair completes. VC_NONE rather
      // than VC_BUFFER: the drain loop stops on VC_BUFFER, and the partner is already
      // sitting in the decoder.
      if (!m_multiviewPairer.AddFrame(m_pFrame, m_stereoMode, m_pBaseViewFrame,
                                      m_pDependentViewFrame))
        return VC_NONE;

      return PictureFromViewPair(pVideoPicture) ? VC_PICTURE : VC_ERROR;
    }
  }

  if (!SetPictureParams(pVideoPicture))
    return VC_ERROR;

  return VC_PICTURE;
}

bool CDVDVideoCodecDRMPRIME::GetCodecStats(double& pts, int& droppedFrames, int& skippedPics)
{
  pts = m_decoderPts;

  droppedFrames = m_droppedFrames ? m_droppedFrames : -1;
  m_droppedFrames = 0;

  // no post processing that can be skipped independently of the decode
  skippedPics = -1;

  return true;
}

void CDVDVideoCodecDRMPRIME::SetCodecControl(int flags)
{
  m_codecControlFlags = flags;

  if (m_pCodecContext)
  {
    if ((flags & DVD_CODEC_CTRL_DROP_ANY) != 0)
    {
      m_pCodecContext->skip_frame = AVDISCARD_NONREF;
      m_pCodecContext->skip_idct = AVDISCARD_NONREF;
      m_pCodecContext->skip_loop_filter = AVDISCARD_NONREF;
    }
    else
    {
      m_pCodecContext->skip_frame = AVDISCARD_DEFAULT;
      m_pCodecContext->skip_idct = AVDISCARD_DEFAULT;
      m_pCodecContext->skip_loop_filter = AVDISCARD_DEFAULT;
    }
  }
}
