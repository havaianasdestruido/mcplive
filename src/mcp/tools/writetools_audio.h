/*
    SPDX-FileCopyrightText: 2026 mcplive contributors
    SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/
#pragma once

namespace Mcp {

class ToolRegistry;

/** Register the audio write tool: audio_edit (get, set_volume, set_pan,
 *  set_fade, set_mute, set_solo, loudness_measure, loudness_adjust,
 *  ducking, extract_audio). Mutations run through runMutation (one named
 *  undo step, dry_run, expected_revision, permission gate); get and
 *  loudness_measure are read-only and honor expected_revision.
 *  set_volume/set_pan replace any keyframed envelope on the target
 *  (reported as replaced_keyframes); fades are 0..clip duration; solo
 *  unmutes the soloed track and mutes the other audio tracks. Volume uses the built-in "volume"
 *  effect (level in dB, -100..50), pan the "audiopan" effect (-1..1),
 *  fades the clip fade effects. Loudness is measured with ffmpeg's
 *  ebur128 analysis (integrated LUFS) on the clip source file.
 *  Ducking is simplified/static: volume keyframes on the music track
 *  dipping during voice-clip spans (no live sidechain). extract_audio
 *  writes a file via ffmpeg (not undoable; overwrite needs confirm_token).
 *  Must be called on the GUI thread; handlers must be invoked there too. */
void registerAudioWriteTools(ToolRegistry &registry);

} // namespace Mcp
