/*
 *  Copyright (C) 2018 Team Kodi
 *  This file is part of Kodi - https://kodi.tv
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSES/README.md for more information.
 */

#pragma once

#include "cores/VideoPlayer/Buffers/DmaBufIdentityCache.h"
#include "cores/VideoPlayer/Interface/StreamInfo.h"
#include "threads/SystemClock.h"
#include "utils/Geometry.h"
#include "windowing/gbm/VideoLayerBridge.h"

#include <array>
#include <cstdint>
#include <memory>
#include <span>

#include <drm_mode.h>

namespace KODI
{
namespace WINDOWING
{
namespace GBM
{
class CDRMAtomic;
}
} // namespace WINDOWING
} // namespace KODI

class CVideoBufferDRMPRIME;
struct VideoPicture;

class CVideoLayerBridgeDRMPRIME : public KODI::WINDOWING::GBM::CVideoLayerBridge
{
public:
  //! \brief One scanout rectangle pair: a crop of the buffer onto a screen area.
  struct PlaneRects
  {
    CRect source;
    CRect dest;
  };

  CVideoLayerBridgeDRMPRIME(std::shared_ptr<KODI::WINDOWING::GBM::CDRMAtomic> drm);
  ~CVideoLayerBridgeDRMPRIME() override;
  void Disable() override;

  virtual void Configure(CVideoBufferDRMPRIME* buffer);

  /*!
   * \brief Scan the buffer out on the video plane(s).
   *
   * One entry presents the buffer on the single video plane. Two entries need
   * a second video plane and present one stereoscopic eye on each; the second
   * is ignored if no second plane was claimed.
   */
  virtual void SetVideoPlane(CVideoBufferDRMPRIME* buffer, std::span<const PlaneRects> rects);
  virtual void UpdateVideoPlane();

protected:
  std::shared_ptr<KODI::WINDOWING::GBM::CDRMAtomic> m_DRM;

private:
  //! \brief Queue the colour encoding and range of the video plane
  void AddColorProperties(const VideoPicture& picture);
  void AddGeometryProperties();
  void AddPlaneProperties();
  void Acquire(CVideoBufferDRMPRIME* buffer, uint32_t fbId);
  void Release(CVideoBufferDRMPRIME* buffer);
  bool PrepareBuffer(CVideoBufferDRMPRIME* buffer);
  //! \brief Convert the buffer's descriptor to a framebuffer; 0 on failure.
  uint32_t CreateFramebuffer(CVideoBufferDRMPRIME* buffer);
  //! \brief The part of the buffer to show, in whole pixels
  static CRect GetPixelSource(const CVideoBufferDRMPRIME& buffer, const CRect& srcRect);
  /*!
   * \brief Count the release of the previously presented buffer as safe or not.
   *
   * Call immediately before letting go of m_prev_buffer.
   */
  void CheckScanoutRelease();

  static constexpr size_t MAX_VIDEO_PLANES = 2;
  static constexpr size_t MAX_FB_CACHE = 32;

  DRMPRIME::CDmaBufIdentityCache m_fbCache{MAX_FB_CACHE, "bridge-fb"};
  std::array<PlaneRects, MAX_VIDEO_PLANES> m_planeRects;
  size_t m_planeCount{0};
  //! Every plane in use has taken a position and size for this video
  bool m_hasGeometry{false};
  CVideoBufferDRMPRIME* m_buffer = nullptr;
  CVideoBufferDRMPRIME* m_prev_buffer = nullptr;
  uint32_t m_fb_id{0};
  uint32_t m_prev_fb_id{0};

  //! Commit that presents m_buffer, i.e. that takes m_prev_buffer off screen.
  uint64_t m_commitSeq{0};
  unsigned int m_releases{0};
  unsigned int m_earlyReleases{0};
  unsigned int m_indeterminateReleases{0};
  unsigned int m_loggedEarlyReleases{0};
  XbmcThreads::EndTime<> m_earlyReleaseLogTimer;
};
