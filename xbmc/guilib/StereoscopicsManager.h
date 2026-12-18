/*
 *  Copyright (C) 2005-2018 Team Kodi
 *  This file is part of Kodi - https://kodi.tv
 *
 *  SPDX-License-Identifier: LGPL-2.1-or-later
 *  See LICENSES/README.md for more information.
 */

#pragma once

/*!
 * @file StereoscopicsManager.cpp
 * @brief This class acts as container for stereoscopic related functions
 */

#include "guilib/IMsgTargetCallback.h"
#include "messaging/ApplicationMessenger.h"
#include "rendering/RenderSystemTypes.h"
#include "settings/lib/ISettingCallback.h"
#include "windowing/Resolution.h"

#include <atomic>
#include <stdlib.h>

class CAction;
class CDataCacheCore;
class CGUIWindowManager;
class CSettings;

enum STEREOSCOPIC_PLAYBACK_MODE
{
  STEREOSCOPIC_PLAYBACK_MODE_ASK,
  STEREOSCOPIC_PLAYBACK_MODE_PREFERRED,
  STEREOSCOPIC_PLAYBACK_MODE_MONO,

  STEREOSCOPIC_PLAYBACK_MODE_IGNORE = 100,
};

class CStereoscopicsManager : public ISettingCallback,
                              public IMsgTargetCallback
{
public:
  CStereoscopicsManager();

  ~CStereoscopicsManager(void) override;

  void Initialize();

  RenderStereoMode GetStereoMode(void) const;
  std::string DetectStereoModeByString(const std::string& needle) const;
  std::string GetLabelForStereoMode(const RenderStereoMode mode) const;

  void SetStereoMode(const RenderStereoMode mode);

  static const char* ConvertGuiStereoModeToString(const RenderStereoMode mode);
  /**
   * @brief Converts a stereoscopics related action/command from Builtins and JsonRPC into the according cAction ID.
   * @param command The command/action
   * @param parameter The parameter of the command
   * @return The integer of the according cAction or -1 if not valid
   */
  static CAction ConvertActionCommandToAction(const std::string &command, const std::string &parameter);
  static std::string NormalizeStereoMode(const std::string &mode);

  void OnSettingChanged(const std::shared_ptr<const CSetting>& setting) override;
  void OnStreamChange();

  /*!
   * \brief Whether the stereo mode of the stream being played has been settled.
   *
   * A stereoscopic source's display mode follows from its stereo mode, so until this is
   * true there is nothing to choose one against and the choice is left alone. Settled
   * the moment the stream is announced, which is well before its first picture.
   */
  bool IsStereoModeSettled() const { return m_stereoModeSettled; }

  /*!
   * \brief The display mode the video being played needs in a given arrangement.
   *
   * Asked by CGraphicContext::Flip() as it applies a stereo mode, so that the display is
   * reconfigured once for both.
   *
   * \param mode the stereo output arrangement about to be applied
   * \return the display mode, or RES_INVALID when nothing is playing or playback is not
   *         allowed to change the display mode
   */
  RESOLUTION GetResolutionForPlayingVideo(RenderStereoMode mode) const;

  //! \brief Choose and apply the stereo mode the stream that just started calls for.
  void UpdateStereoModeForStream();
  bool OnMessage(CGUIMessage &message) override;
  /*!
   * @brief Handle 3D specific cActions
   * @param action The action to process
   * @return True if action could be handled, false otherwise.
   */
  bool OnAction(const CAction &action);

private:
  RenderStereoMode GetNextSupportedStereoMode(const RenderStereoMode currentMode,
                                              int step = 1) const;
  RenderStereoMode GetStereoModeByUserChoice() const;
  RenderStereoMode GetStereoModeOfPlayingVideo(void) const;
  RenderStereoMode GetPreferredPlaybackMode(void) const;
  std::string GetVideoStereoMode() const;
  bool IsVideoStereoscopic() const;

  //! \brief Whether what is playing is showing a disc menu.
  static bool IsPlayerInMenu();

  void SetStereoModeByUser(const RenderStereoMode mode);

  /*! Whether the stereo mode of the stream being played has been settled - see
      IsStereoModeSettled(). Set from the player's event thread, read on the render thread. */
  std::atomic<bool> m_stereoModeSettled{false};

  KODI::MESSAGING::ThreadMessageCallback m_streamChangeCallback;
  //! Set on the app thread while the playback mode question is open.
  bool m_asking = false;

  void ApplyStereoMode(const RenderStereoMode mode, bool notify = true);
  void OnPlaybackStopped(void);

  /**
   * @brief will convert a string representation into a GUI stereo mode
   * @param mode The string to convert
   * @return RenderStereoMode::UNDEFINED if not found, otherwise the according int of the RenderStereoMode enum
   */
  static RenderStereoMode ConvertStringToGuiStereoMode(const std::string& mode);
  static RenderStereoMode ConvertVideoToGuiStereoMode(const std::string& mode);

  // Construction parameters
  std::shared_ptr<CSettings> m_settings;

  // Stereoscopic parameters
  RenderStereoMode m_stereoModeSetByUser;
  RenderStereoMode m_lastStereoModeSetByUser;
};
