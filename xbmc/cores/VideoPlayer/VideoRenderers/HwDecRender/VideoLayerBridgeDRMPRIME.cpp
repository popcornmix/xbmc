/*
 *  Copyright (C) 2017-2018 Team Kodi
 *  This file is part of Kodi - https://kodi.tv
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSES/README.md for more information.
 */

#include "VideoLayerBridgeDRMPRIME.h"

#include "ServiceBroker.h"
#include "cores/VideoPlayer/Buffers/VideoBufferDRMPRIME.h"
#include "utils/MathUtils.h"
#include "utils/log.h"
#include "windowing/WinSystem.h"
#include "windowing/gbm/drm/DRMAtomic.h"

#include <algorithm>
#include <utility>

using namespace std::chrono_literals;
using namespace KODI::WINDOWING::GBM;
using namespace DRMPRIME;

namespace
{
//! How often the early release counters are logged while releases are early
constexpr auto EARLY_RELEASE_LOG_INTERVAL = 5000ms;
} // namespace

CVideoLayerBridgeDRMPRIME::CVideoLayerBridgeDRMPRIME(std::shared_ptr<CDRMAtomic> drm)
  : m_DRM(std::move(drm))
{
}

CVideoLayerBridgeDRMPRIME::~CVideoLayerBridgeDRMPRIME()
{
  for (auto* buffer : m_prevBuffers)
    Release(buffer);
  for (auto* buffer : m_buffers)
    Release(buffer);

  // the plane-off commit from Disable has run by now, so these are plain frees
  for (uint32_t fbId : m_fbCache.TakeAll())
    drmModeRmFB(m_DRM->GetFileDescriptor(), fbId);
}

void CVideoLayerBridgeDRMPRIME::Disable()
{
  auto plane = m_DRM->GetVideoPlane();
  if (!plane)
    return;

  // disable video plane
  m_DRM->AddProperty(plane, "FB_ID", 0);
  m_DRM->AddProperty(plane, "CRTC_ID", 0);

  if (auto* plane2 = m_DRM->GetVideoPlane2())
  {
    m_DRM->AddProperty(plane2, "FB_ID", 0);
    m_DRM->AddProperty(plane2, "CRTC_ID", 0);
  }
}

void CVideoLayerBridgeDRMPRIME::Present(const BufferSet& buffers, const FbIdSet& fbIds)
{
  // Presenting the same buffers again - the framebuffer can still have changed under
  // them, so take the ids, but nothing has left the screen.
  if (buffers == m_buffers)
  {
    m_fbIds = fbIds;
    return;
  }

  // release the buffers that are no longer presented on screen
  CheckScanoutRelease();
  for (auto* buffer : m_prevBuffers)
    Release(buffer);

  // release the buffers currently being presented next call
  m_prevBuffers = m_buffers;
  m_prevFbIds = m_fbIds;

  // reference count the buffers that are going to be presented on screen
  m_buffers = buffers;
  m_fbIds = fbIds;
  for (auto* buffer : m_buffers)
    if (buffer)
      buffer->Acquire();

  // The plane properties for these buffers go into the pending atomic request, so
  // the next commit is the one that will put them on screen.
  m_commitSeq = m_DRM->GetNextCommitSequence();
}

void CVideoLayerBridgeDRMPRIME::CheckScanoutRelease()
{
  if (!m_prevBuffers[0])
    return;

  m_releases++;

  // m_prevBuffers are only off screen once the commit that presented m_buffers in
  // their place has flipped. Holding just the two generations assumes that has
  // happened by the time the next buffer arrives, which is true of a one frame
  // deep present pipeline. Count where it has not: the buffer goes back to the
  // decoder pool while the plane is still scanning it out, and whatever the
  // decoder writes there next appears on screen for a frame.
  switch (m_DRM->GetCommitState(m_commitSeq))
  {
    case CDRMAtomic::CommitState::COMPLETE:
      return;
    case CDRMAtomic::CommitState::UNKNOWN:
      m_indeterminateReleases++;
      return;
    case CDRMAtomic::CommitState::PENDING:
      m_earlyReleases++;
      break;
  }

  // The timer starts expired, so the first one is logged as it happens and the
  // rest are summarised - at a display rate this can be every frame.
  if (!m_earlyReleaseLogTimer.IsTimePast())
    return;

  m_earlyReleaseLogTimer.Set(EARLY_RELEASE_LOG_INTERVAL);

  CLog::LogF(LOGWARNING,
             "buffer released while the commit replacing it on screen was still pending: {} in "
             "the last {}s - totals: early:{} of {} releases (indeterminate:{})",
             m_earlyReleases - m_loggedEarlyReleases, EARLY_RELEASE_LOG_INTERVAL.count() / 1000,
             m_earlyReleases, m_releases, m_indeterminateReleases);

  m_loggedEarlyReleases = m_earlyReleases;
}

void CVideoLayerBridgeDRMPRIME::Release(CVideoBufferDRMPRIME* buffer)
{
  if (!buffer)
    return;

  buffer->Release();
}

uint32_t CVideoLayerBridgeDRMPRIME::FramebufferFor(CVideoBufferDRMPRIME* buffer)
{
  if (!buffer->AcquireDescriptor())
  {
    CLog::Log(LOGERROR, "CVideoLayerBridgeDRMPRIME::{} - failed to acquire descriptor",
              __FUNCTION__);
    return 0;
  }

  const auto identity =
      DRMPRIME::GetDmaBufIdentity(buffer->GetDescriptor(), buffer->GetWidth(), buffer->GetHeight());
  if (!identity)
  {
    buffer->ReleaseDescriptor();
    CLog::Log(LOGERROR, "CVideoLayerBridgeDRMPRIME::{} - failed to identify buffer memory",
              __FUNCTION__);
    return 0;
  }

  uint32_t fbId = m_fbCache.Lookup(*identity);
  if (!fbId)
  {
    fbId = CreateFramebuffer(buffer);
    if (fbId)
      m_fbCache.Insert(*identity, fbId);
  }
  buffer->ReleaseDescriptor();

  return fbId;
}

uint32_t CVideoLayerBridgeDRMPRIME::CreateFramebuffer(CVideoBufferDRMPRIME* buffer)
{
  AVDRMFrameDescriptor* descriptor = buffer->GetDescriptor();
  uint32_t fbId = 0;
  uint32_t objectHandles[AV_DRM_MAX_PLANES] = {};
  uint32_t handles[4] = {}, pitches[4] = {}, offsets[4] = {}, flags = 0;
  uint64_t modifier[4] = {};
  int ret = 0;

  // convert Prime FD to GEM handle
  for (int object = 0; object < descriptor->nb_objects; object++)
  {
    ret = drmPrimeFDToHandle(m_DRM->GetFileDescriptor(), descriptor->objects[object].fd,
                             &objectHandles[object]);
    if (ret < 0)
    {
      CLog::Log(LOGERROR,
                "CVideoLayerBridgeDRMPRIME::{} - failed to convert prime fd {} to gem handle {}, "
                "ret = {}",
                __FUNCTION__, descriptor->objects[object].fd, objectHandles[object], ret);
      break;
    }
  }

  if (ret == 0)
  {
    AVDRMLayerDescriptor* layer = &descriptor->layers[0];

    for (int plane = 0; plane < layer->nb_planes; plane++)
    {
      int object = layer->planes[plane].object_index;
      uint32_t handle = objectHandles[object];
      if (handle)
      {
        handles[plane] = handle;
        pitches[plane] = layer->planes[plane].pitch;
        offsets[plane] = layer->planes[plane].offset;
        modifier[plane] = descriptor->objects[object].format_modifier;
      }
    }

    if (modifier[0] && modifier[0] != DRM_FORMAT_MOD_INVALID)
      flags = DRM_MODE_FB_MODIFIERS;

    // add the video frame FB
    ret = drmModeAddFB2WithModifiers(m_DRM->GetFileDescriptor(), buffer->GetWidth(),
                                     buffer->GetHeight(), layer->format, handles, pitches, offsets,
                                     modifier, &fbId, flags);
    if (ret < 0)
      CLog::Log(LOGERROR,
                "CVideoLayerBridgeDRMPRIME::{} - failed to add fb, format {:#x} modifier {:#x} "
                "ret = {}",
                __FUNCTION__, layer->format, modifier[0], ret);
  }

  // close the GEM handles now: the fb holds its own references, and the
  // dedup entry drops with them, so a later importer of this dma-buf (the
  // screencap EGL import) solely owns a fresh handle instead of sharing ours
  for (int i = 0; i < AV_DRM_MAX_PLANES; i++)
  {
    if (objectHandles[i])
    {
      struct drm_gem_close gem_close;
      gem_close.handle = objectHandles[i];
      drmIoctl(m_DRM->GetFileDescriptor(), DRM_IOCTL_GEM_CLOSE, &gem_close);
    }
  }

  if (ret < 0)
    return 0;

  return fbId;
}

void CVideoLayerBridgeDRMPRIME::ReapFramebuffers()
{
  const std::array<uint32_t, MAX_VIDEO_PLANES * 2> presented{
      m_fbIds[0], m_fbIds[1], m_prevFbIds[0], m_prevFbIds[1]};

  for (uint32_t doomed : m_fbCache.Reap(presented))
    drmModeRmFB(m_DRM->GetFileDescriptor(), doomed);
}

void CVideoLayerBridgeDRMPRIME::Configure(CVideoBufferDRMPRIME* buffer)
{
  m_hasGeometry = false;

  // a new renderer generation brings a new buffer pool; old entries can never match again
  m_fbCache.InvalidateAll();
  ReapFramebuffers();
}

void CVideoLayerBridgeDRMPRIME::AddColorProperties(const VideoPicture& picture)
{
  for (auto* plane : {m_DRM->GetVideoPlane(), m_DRM->GetVideoPlane2()})
  {
    if (!plane)
      continue;

    std::optional<uint64_t> colorEncoding =
        plane->GetPropertyEnumValue("COLOR_ENCODING", GetColorEncoding(picture));
    if (colorEncoding)
      m_DRM->AddProperty(plane, "COLOR_ENCODING", colorEncoding.value());

    std::optional<uint64_t> colorRange =
        plane->GetPropertyEnumValue("COLOR_RANGE", GetColorRange(picture));
    if (colorRange)
      m_DRM->AddProperty(plane, "COLOR_RANGE", colorRange.value());
  }
}

CRect CVideoLayerBridgeDRMPRIME::GetPixelSource(const CVideoBufferDRMPRIME& buffer,
                                                const CRect& srcRect)
{
  // A picture cut to its content or to the screen's shape shows only part of the buffer. Some
  // drivers refuse a source on odd pixels in a subsampled format, so a cut edge moves inwards to
  // an even one.
  const int width = static_cast<int>(buffer.GetWidth());
  const int height = static_cast<int>(buffer.GetHeight());
  const auto first = [](float edge) { return (std::max(0, MathUtils::round_int(edge)) + 1) & ~1; };
  const auto last = [](float edge, int limit)
  {
    const int pixel = MathUtils::round_int(edge);
    return pixel >= limit ? limit : pixel & ~1;
  };
  int srcX1 = first(srcRect.x1);
  int srcY1 = first(srcRect.y1);
  int srcX2 = last(srcRect.x2, width);
  int srcY2 = last(srcRect.y2, height);
  if (srcX2 <= srcX1 || srcY2 <= srcY1)
  {
    srcX1 = srcY1 = 0;
    srcX2 = width;
    srcY2 = height;
  }

  return CRect(srcX1, srcY1, srcX2, srcY2);
}

void CVideoLayerBridgeDRMPRIME::SetVideoPlane(std::span<const PlaneLayer> layers)
{
  if (!m_DRM->GetVideoPlane() || layers.empty())
    return;

  const size_t used =
      std::min(layers.size(), m_DRM->GetVideoPlane2() ? MAX_VIDEO_PLANES : size_t{1});

  BufferSet buffers{};
  FbIdSet fbIds{};
  for (size_t i = 0; i < used; i++)
  {
    fbIds[i] = FramebufferFor(layers[i].buffer);
    if (!fbIds[i])
      return;
    buffers[i] = layers[i].buffer;
  }

  Present(buffers, fbIds);

  // reap after the id shift so protection covers the newly presented buffers
  ReapFramebuffers();

  if (used != m_planeCount)
    m_hasGeometry = false;
  m_planeCount = used;

  for (size_t i = 0; i < used; i++)
    m_planeRects[i] = {GetPixelSource(*layers[i].buffer, layers[i].source), layers[i].dest};

  AddPlaneProperties();
  AddGeometryProperties();
}

void CVideoLayerBridgeDRMPRIME::UpdateVideoPlane()
{
  if (!m_buffers[0] || !m_fbIds[0])
    return;

  // release the buffers that are no longer presented on screen
  CheckScanoutRelease();
  for (auto*& buffer : m_prevBuffers)
  {
    Release(buffer);
    buffer = nullptr;
  }

  AddPlaneProperties();
}

void CVideoLayerBridgeDRMPRIME::AddPlaneProperties()
{
  CDRMPlane* planes[] = {m_DRM->GetVideoPlane(), m_DRM->GetVideoPlane2()};
  if (!planes[0])
    return;

  // send the colours with every frame, a refused commit drops it
  AddColorProperties(m_buffers[0]->GetPicture());

  for (size_t i = 0; i < m_planeCount; i++)
  {
    if (!planes[i])
      continue;

    m_DRM->AddProperty(planes[i], "FB_ID", m_fbIds[i]);
    m_DRM->AddProperty(planes[i], "CRTC_ID", m_DRM->GetCrtc()->GetCrtcId());
  }

  // Detach a claimed second plane that this frame does not use, so a switch out
  // of a split stereo mode does not leave the second eye on screen.
  if (planes[1] && m_planeCount < 2)
  {
    m_DRM->AddProperty(planes[1], "FB_ID", 0);
    m_DRM->AddProperty(planes[1], "CRTC_ID", 0);
  }

  // A refused commit drops the position and size. Send them again only until the plane has taken
  // them once for this video, otherwise a refused size would block every repeated picture.
  if (!m_hasGeometry)
  {
    m_hasGeometry = true;
    for (size_t i = 0; i < m_planeCount; i++)
    {
      const CRect& source = m_planeRects[i].source;
      if (planes[i] &&
          (planes[i]->GetPropertyValue("SRC_W") != static_cast<uint64_t>(source.Width()) << 16 ||
           planes[i]->GetPropertyValue("SRC_H") != static_cast<uint64_t>(source.Height()) << 16))
        m_hasGeometry = false;
    }
    if (!m_hasGeometry)
      AddGeometryProperties();
  }
}

void CVideoLayerBridgeDRMPRIME::AddGeometryProperties()
{
  CDRMPlane* planes[] = {m_DRM->GetVideoPlane(), m_DRM->GetVideoPlane2()};
  for (size_t i = 0; i < m_planeCount; i++)
  {
    auto* plane = planes[i];
    if (!plane)
      continue;

    const auto& [source, dest] = m_planeRects[i];
    m_DRM->AddProperty(plane, "SRC_X", static_cast<uint64_t>(source.x1) << 16);
    m_DRM->AddProperty(plane, "SRC_Y", static_cast<uint64_t>(source.y1) << 16);
    m_DRM->AddProperty(plane, "SRC_W", static_cast<uint64_t>(source.Width()) << 16);
    m_DRM->AddProperty(plane, "SRC_H", static_cast<uint64_t>(source.Height()) << 16);
    // The CRTC rect addresses the composited output, which is not subsampled, so
    // it needs no even alignment - and must not be forced to it. Frame packing
    // starts the second eye at vdisplay + vblank, which is odd for 1080p24
    // (1080 + 45 = 1125); rounding that down to 1124 shifts one eye up a line and
    // takes its last line from the active space gap. Use the rounded edges so the
    // position and the size stay consistent with each other.
    const int32_t dstX1 = MathUtils::round_int(static_cast<double>(dest.x1));
    const int32_t dstY1 = MathUtils::round_int(static_cast<double>(dest.y1));
    const int32_t dstX2 = MathUtils::round_int(static_cast<double>(dest.x2));
    const int32_t dstY2 = MathUtils::round_int(static_cast<double>(dest.y2));

    m_DRM->AddProperty(plane, "CRTC_X", dstX1);
    m_DRM->AddProperty(plane, "CRTC_Y", dstY1);
    m_DRM->AddProperty(plane, "CRTC_W", static_cast<uint32_t>(std::max(0, dstX2 - dstX1)));
    m_DRM->AddProperty(plane, "CRTC_H", static_cast<uint32_t>(std::max(0, dstY2 - dstY1)));
  }
}
