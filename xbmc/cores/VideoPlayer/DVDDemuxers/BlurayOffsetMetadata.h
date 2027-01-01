/*
 *  Copyright (C) 2026 Team Kodi
 *  This file is part of Kodi - https://kodi.tv
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSES/README.md for more information.
 */

#pragma once

#include "threads/CriticalSection.h"

#include <cstddef>
#include <cstdint>
#include <deque>
#include <optional>
#include <string_view>
#include <vector>

namespace KODI::VIDEO::BLURAY
{

//! Most offset sequences a Blu-ray 3D title can carry.
inline constexpr unsigned int MAX_OFFSET_SEQUENCES{32};

//! The playlist's way of saying a stream follows no offset sequence.
inline constexpr unsigned int NO_OFFSET_SEQUENCE{0xff};

/*!
 * \brief The plane offsets one GOP of a Blu-ray 3D dependent view carries.
 *
 * A "1 plane + offset" title sends one monoscopic subtitle plane and asks the player to
 * place it in depth by shifting it horizontally, by its own amount each frame. The amounts
 * are carried in the dependent view as up to 32 independent sequences, one of which a
 * subtitle stream follows; the playlist says which (StreamInformation::offsetSequenceId).
 */
struct OffsetMetadata
{
  unsigned int sequences{0};
  unsigned int frames{0};

  //! sequences * frames entries in plane pixels, sequence-major.
  std::vector<int8_t> offsets;

  //! \brief The offset of one frame of one sequence, or 0 for anything out of range.
  int Offset(unsigned int sequence, unsigned int frame) const;
};

/*!
 * \brief Read the offset metadata of one dependent view access unit.
 *
 * \param data an Annex B access unit of the MVC dependent view
 * \param size its length
 * \param metadata filled in when the access unit carries offset metadata
 * \return true when it does, which is once per GOP
 */
bool ParseOffsetMetadata(const uint8_t* data, size_t size, OffsetMetadata& metadata);

/*!
 * \brief The same for an access unit whose NAL units are length-prefixed (ISO 14496-15
 *        avcC), as a matroska or mp4 remux of an MVC disc carries them.
 *
 * \param nalLengthSize the size of the length field in bytes, from the avcC box
 */
bool ParseOffsetMetadataAvcc(const uint8_t* data,
                             size_t size,
                             unsigned int nalLengthSize,
                             OffsetMetadata& metadata);

//! \brief The offset sequence MakeMKV's "3d-plane" tag names for a subtitle stream: 0-31,
//!        NO_OFFSET_SEQUENCE, or nothing when the value is neither.
std::optional<unsigned int> ParseOffsetSequenceTag(std::string_view value);

/*!
 * \brief The offset metadata of the GOPs around the current position.
 *
 * Written by the demuxer as the dependent view is read and read by the render thread a few
 * seconds later, so it holds its own lock; the demuxer runs ahead by no more than the demux
 * buffer, which is why so few entries need keeping.
 */
class COffsetMetadataStore
{
public:
  /*!
   * \brief Keep the metadata of one GOP.
   * \param startPts presentation time of the first frame the metadata describes
   * \param frameDuration a frame's worth of presentation time
   */
  void Add(double startPts, double frameDuration, OffsetMetadata&& metadata);

  //! \brief A later access unit of the newest block's GOP. Its metadata starts at the first
  //!        frame shown, which in an open GOP is a leading frame decoded after the carrier.
  void NoteFrame(double pts);

  //! \brief The player's timestamp correction for the blocks added since the last call.
  void ApplyCorrection(double correction);

  //! \brief The offset a sequence asks for at the corrected time \p pts, or 0 when nothing
  //!        describes it.
  int GetOffset(double pts, unsigned int sequence) const;

  void Flush();

private:
  //! Enough to cover the demux buffer several times over; a GOP is around a second.
  static constexpr size_t MAX_ENTRIES{32};

  //! More than an open GOP's leading frames: a timestamp further back is a discontinuity.
  static constexpr double MAX_LEADING_FRAMES{8.0};

  struct SEntry
  {
    double startPts{0.0};
    double frameDuration{0.0};
    OffsetMetadata metadata;
    std::optional<double> correction;
  };

  mutable CCriticalSection m_section;
  std::deque<SEntry> m_entries;
};

/*!
 * \brief The offset sequence the subtitle stream follows, for each part of the player's time.
 *
 * The playlist names it for each play item, and a play item is read seconds before it is
 * shown. Until then the pictures on screen follow the sequence of the one before. -1 is none.
 */
class COffsetSequenceHistory
{
public:
  //! \brief Every picture follows \p sequence.
  void Reset(int sequence);

  //! \brief The pictures from \p pts on follow \p sequence.
  void Change(double pts, int sequence);

  int At(double pts) const;
  int Latest() const { return m_changes.back().sequence; }

private:
  static constexpr size_t MAX_CHANGES{16};

  struct SChange
  {
    double pts;
    int sequence;
  };

  std::deque<SChange> m_changes{{0.0, -1}};
};

} // namespace KODI::VIDEO::BLURAY
