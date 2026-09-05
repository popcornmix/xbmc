/*
 *  Copyright (C) 2017-2018 Team Kodi
 *  This file is part of Kodi - https://kodi.tv
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSES/README.md for more information.
 */

#pragma once

#include "cores/VideoPlayer/VideoRenderers/BaseRenderer.h"
#include "rendering/RenderSystemTypes.h"

class CVideoBuffer;
class CVideoLayerBridgeDRMPRIME;

class CRendererDRMPRIME : public CBaseRenderer
{
public:
  CRendererDRMPRIME();
  ~CRendererDRMPRIME() override;

  // Registration
  static CBaseRenderer* Create(CVideoBuffer* buffer);
  static void Register();

  // Player functions
  bool Configure(const VideoPicture& picture, float fps, unsigned int orientation) override;
  bool IsConfigured() override { return m_bConfigured; }
  void AddVideoPicture(const VideoPicture& picture, int index) override;
  void UnInit() override {}
  bool Flush(bool saveBuffers) override;
  void ReleaseBuffer(int idx) override;
  bool NeedBuffer(int idx) override;
  bool IsGuiLayer() override { return false; }
  bool CaptureVideoFrame(const KODI::RENDERING::CAPTURE::CaptureSpec& spec,
                         KODI::RENDERING::CAPTURE::CaptureResult& result) override;
  CRenderInfo GetRenderInfo() override;
  void Update() override;
  void RenderUpdate(
      int index, int index2, bool clear, unsigned int flags, unsigned int alpha) override;
  bool ConfigChanged(const VideoPicture& picture) override;
  bool UpdateLightMetadata(const VideoPicture& picture) override;
  bool SupportsLiveHDRMetadata() const override;

  // Feature support
  bool SupportsMultiPassRendering() override { return false; }
  bool Supports(ERENDERFEATURE feature) const override;
  bool Supports(ESCALINGMETHOD method) const override;

protected:
  void ManageRenderArea() override;

private:
  //! \brief Geometry for a split stereo mode. False for any other mode, leaving
  //!        the geometry to ManageRenderArea.
  bool SetStereoPlaneGeometry();
  //! \brief Single-plane fallback: the whole packed frame on the whole screen.
  bool SetPackedPlaneGeometry(RenderStereoMode stereoMode);
  //! \brief Record what the video plane(s) have to be able to scan out.
  bool CachePlaneParams(const VideoPicture& picture);
  //! \brief Reclaim any video plane a display mode change has taken away.
  void EnsurePlanes();

  bool m_bConfigured = false;
  int m_iLastRenderBuffer = -1;

  //! Buffer properties the video plane(s) have to support, cached so a plane
  //! can be reclaimed after a reassignment.
  struct
  {
    uint32_t format{0};
    uint64_t modifier{0};
    uint64_t width{0};
    uint64_t height{0};
  } m_planeParams;
  bool m_stereoPlaneWanted{false};

  //! Number of video planes in use: 2 while scanning out an eye per plane.
  size_t m_planeCount{1};
  //! Whether the first plane shows the picture's second view. Where the views are
  //! packed the crop already picks the eye, and this stays false.
  bool m_planeViewSwapped{false};
  CRect m_planeSourceRect;
  CRect m_planeDestRect;
  CRect m_planeSourceRect2;
  CRect m_planeDestRect2;
  //! \brief The layout last given to the video plane(s).
  size_t m_shownPlaneCount{0};
  CRect m_shownSourceRect;
  CRect m_shownDestRect;

  std::shared_ptr<CVideoLayerBridgeDRMPRIME> m_videoLayerBridge;

  struct BUFFER
  {
    CVideoBuffer* videoBuffer = nullptr;
    //! The second eye, when the decoder kept the views in a buffer each.
    CVideoBuffer* videoBuffer2 = nullptr;
  } m_buffers[NUM_BUFFERS];
};
