/* SPDX-License-Identifier: GPL-2.0 */
#ifndef __HIBY_SOUND_SWITCH_H__
#define __HIBY_SOUND_SWITCH_H__

// The state of a switch of hiby-sound-switch: 1 plugged, 0 not (also for a
// name it does not have), -ENODEV while it has not probed.
int hiby_sound_switch_get(const char *name);

#endif
