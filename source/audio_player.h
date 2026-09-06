/*
    audio_player.h - background "channel music" playback (WAV/BRSTM)

    Copyright (C) 2025  Retro Rewind Team

    This program is free software: you can redistribute it and/or modify
    it under the terms of the GNU General Public License as published by
    the Free Software Foundation, either version 3 of the License, or
    (at your option) any later version.

    This program is distributed in the hope that it will be useful,
    but WITHOUT ANY WARRANTY; without even the implied warranty of
    MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
    GNU General Public License for more details.

    You should have received a copy of the GNU General Public License
    along with this program.  If not, see <https://www.gnu.org/licenses/>.
*/

#ifndef RRC_AUDIO_PLAYER_H
#define RRC_AUDIO_PLAYER_H

#include <stdbool.h>

/*
 * Picks one random file (.wav or .brstm, case-insensitive) from
 * "<sd root>/<channel dir>/ChannelMusic" and starts looping background
 * playback.
 *
 * If the folder doesn't exist, is empty, or the chosen file can't be
 * parsed, this simply does nothing (no menu music) rather than
 * failing loudly - background music is a nice-to-have, not something
 * that should ever block the launcher.
 *
 * Returns whether playback was actually started.
 */
bool rrc_music_start(void);

/*
 * Must be called before booting a game or exiting the channel. Stops
 * the background thread, stops playback and releases audio resources.
 * Safe to call even if nothing is playing.
 */
void rrc_music_stop(void);

#endif
