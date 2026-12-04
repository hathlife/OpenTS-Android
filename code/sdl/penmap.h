/*******************************************************************************
 *                                O P E N T S
 *******************************************************************************
 * SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright 2026 OpenTS contributors
 *
 * See LICENSE.md for applicable additional terms and warranty disclaimers.
 ******************************************************************************/

#pragma once

#include <SDL3/SDL.h>

//
// Turns a pressure-sensitive pen into the mouse gestures the game understands.
//
// SDL's own translations are off for the pen on Android, so this is the only place its contacts
// are read: a tap clicks, a drag draws the select box, a still press clicks the right button,
// a barrel button pans the view, and the double click the vendor reports as a broadcast arms
// panning for the contacts that follow.
//

/// <summary>
/// Drops the pen's active gesture state, releasing any button it left down.
/// </summary>
void Pen_Reset(void);

/// <summary>
/// Handles one pen event and sends the mouse events it means to the given sink.
/// </summary>
/// <param name="event">The event, whose type is one of the SDL_EVENT_PEN_ ones.</param>
/// <param name="pixel_density">Window pixel density used to convert pan deltas to drawable pixels.</param>
/// <param name="display_scale">Display density scale (physical pixels per dp) for tap dead-zone sizing.</param>
/// <param name="sink">Receives the synthetic mouse events, in order.</param>
/// <returns>bool; Was the event consumed here rather than passed on?</returns>
bool Pen_Handle_Event(SDL_Event const & event, float pixel_density, float display_scale,
	void (*sink)(SDL_Event const &));

/// <summary>
/// Advances pending timed pen gestures: fires a long-press right click and releases synthetic
/// clicks whose hold duration has elapsed. The event pump calls this every pass.
/// </summary>
void Pen_Tick(void (*sink)(SDL_Event const &));

/// <summary>
/// Whether a pen pan owns the pointer right now, so edge scrolling can stand aside.
/// </summary>
bool Pen_Pan_Active(void);

/// <summary>
/// Whether the pen is currently active over the window (hovering or touching) and should
/// display an in-game cursor.
/// </summary>
bool Pen_Cursor_Visible(void);

/// <summary>
/// Suppresses or restores the in-game pen overlay cursor (for example while the terrain
/// placement grid already shows where a building will land).
/// </summary>
void Pen_Set_Cursor_Suppressed(bool suppressed);

/// <summary>
/// Where the pen pointer was last seen, in drawable pixels.
/// </summary>
/// <returns>bool; False before the first pen event.</returns>
bool Pen_Pointer_Position(int & x, int & y);

/// <summary>
/// Timestamp in SDL ticks of the most recent synthetic pointer event from the pen, or 0 if none.
/// </summary>
Uint64 Pen_Last_Activity(void);

/// <summary>
/// Whether the given mouse button is currently held by the pen mapper.
/// </summary>
bool Pen_Button_Down(Uint8 button);

/// <summary>
/// Toggles/arms pan assist for the next contacts. Thread-safe: may be called from the Android
/// UI thread (e.g., from the vendor double-click BroadcastReceiver).
/// </summary>
void Pen_Assist(void);
