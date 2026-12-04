/*******************************************************************************
 *                                O P E N T S
 *******************************************************************************
 * SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright 2026 OpenTS contributors
 *
 * See LICENSE.md for applicable additional terms and warranty disclaimers.
 ******************************************************************************/

#include "always.h"

#include "sdl/touchmap.h"

#include "dbgprint.h"

#include <cmath>
#include <cstring>

namespace
{

/// A lone contact held still for this long fires a pure right click (no preceding left press),
/// so sidebar long presses can pause and then cancel production without resuming on hold.
constexpr Uint64 LONG_PRESS_MS = 400;

/// Radius in density-independent pixels (dp) of the stay-still zone before a lone contact
/// turns into a drag. Kept unified for taps, drags, and long presses so finger wobble inside
/// this radius never aborts a long press or starts an accidental box select.
constexpr float DRAG_THRESHOLD_DP = 8.0f;

/// Minimum drag threshold in window pixels when display scale is small or unavailable.
constexpr float MIN_DRAG_THRESHOLD_PX = 15.0f;

/// Two contacts cannot share a point, so a contact landing here repeats a tracked one.
constexpr float DUPLICATE_CONTACT_PX = 2.0f;

/// Contacts tracked at once: one drives the cursor, a pair pans the view.
constexpr int MAX_FINGERS = 2;

/// A synthesized click stays pressed this long. The game samples the buttons once a frame, so
/// a press and release in the same instant is invisible to it.
constexpr Uint64 CLICK_HOLD_MS = 200;

struct Finger
{
	SDL_FingerID Id = 0;
	float X = 0.0f;
	float Y = 0.0f;
	bool Used = false;
};

enum class Gesture
{
	/// One contact down, no button pressed yet; waiting to resolve as tap, drag, long press, or pan.
	Pending,
	/// A held left button: the select box, or a slider and list drag.
	Drag,
	/// Two contacts panning the view.
	Pan,
	/// A gesture finished; the rest of the contact's events are consumed.
	Done,
};

struct Mapper
{
	Finger Fingers[MAX_FINGERS];
	Gesture Current = Gesture::Pending;
	float OriginX = 0.0f;
	float OriginY = 0.0f;
	float DisplayScale = 1.0f;
	Uint64 Started = 0;
	bool SuppressTap = false;

	float PanLastX = 0.0f;
	float PanLastY = 0.0f;
	int PanX = 0;
	int PanY = 0;

	// The device has no mouse, so the touch layer is the pointer: the platform layer answers
	// the game's cursor and button queries from here.
	float PointerX = 0.0f;
	float PointerY = 0.0f;
	bool HasPointer = false;
	Uint64 LastActivity = 0;
	bool LeftDown = false;
	bool RightDown = false;

	// Scheduled release for synthesized clicks so press and release are always paired across frames.
	bool ReleasePending = false;
	Uint8 ReleaseButton = 0;
	float ReleaseX = 0.0f;
	float ReleaseY = 0.0f;
	Uint64 ReleaseAt = 0;
	bool PanPending = false;
	bool Panning = false;

	// A pen that owns the gesture makes the contacts it also reports meaningless.
	bool IgnoringContacts = false;
};

Mapper MapperState;

int Tracked_Count(void)
{
	int count = 0;
	for (Finger const & finger : MapperState.Fingers) {
		if (finger.Used) {
			count++;
		}
	}
	return(count);
}

bool Tracked(SDL_FingerID id)
{
	for (Finger const & finger : MapperState.Fingers) {
		if (finger.Used && finger.Id == id) {
			return(true);
		}
	}
	return(false);
}

void Tracked_Move(SDL_FingerID id, float x, float y)
{
	for (Finger & finger : MapperState.Fingers) {
		if (finger.Used && finger.Id == id) {
			finger.X = x;
			finger.Y = y;
		}
	}
}

void Tracked_Add(SDL_FingerID id, float x, float y)
{
	for (Finger & finger : MapperState.Fingers) {
		if (!finger.Used) {
			finger.Used = true;
			finger.Id = id;
			finger.X = x;
			finger.Y = y;
			return;
		}
	}
}

void Tracked_Remove(SDL_FingerID id)
{
	Finger kept[MAX_FINGERS];
	int count = 0;
	for (Finger const & finger : MapperState.Fingers) {
		if (finger.Used && finger.Id != id) {
			kept[count++] = finger;
		}
	}

	MapperState.Fingers[0] = {};
	MapperState.Fingers[1] = {};
	for (int index = 0; index < count; index++) {
		MapperState.Fingers[index] = kept[index];
	}
}

void Centroid(float & x, float & y)
{
	float sumx = 0.0f;
	float sumy = 0.0f;
	int count = 0;
	for (Finger const & finger : MapperState.Fingers) {
		if (finger.Used) {
			sumx += finger.X;
			sumy += finger.Y;
			count++;
		}
	}
	float const divisor = (float)(count > 0 ? count : 1);
	x = sumx / divisor;
	y = sumy / divisor;
}

float Distance(float ax, float ay, float bx, float by)
{
	return(std::sqrt((ax - bx) * (ax - bx) + (ay - by) * (ay - by)));
}

float Drag_Threshold(void)
{
	float const scale = MapperState.DisplayScale > 0.0f ? MapperState.DisplayScale : 1.0f;
	float const threshold = DRAG_THRESHOLD_DP * scale;
	return(threshold > MIN_DRAG_THRESHOLD_PX ? threshold : MIN_DRAG_THRESHOLD_PX);
}

void Emit_Motion(void (*sink)(SDL_Event const &), float x, float y)
{
	MapperState.PointerX = x;
	MapperState.PointerY = y;
	MapperState.HasPointer = true;
	MapperState.LastActivity = SDL_GetTicks();

	SDL_Event event;
	SDL_zero(event);
	event.type = SDL_EVENT_MOUSE_MOTION;
	event.motion.x = x;
	event.motion.y = y;
	event.motion.xrel = 0.0f;
	event.motion.yrel = 0.0f;
	sink(event);
}

void Schedule_Release(float x, float y, Uint8 button, Uint64 at)
{
	MapperState.ReleasePending = true;
	MapperState.ReleaseButton = button;
	MapperState.ReleaseX = x;
	MapperState.ReleaseY = y;
	MapperState.ReleaseAt = at;
}

void Emit_Button(void (*sink)(SDL_Event const &), float x, float y, Uint8 button, bool down)
{
	MapperState.PointerX = x;
	MapperState.PointerY = y;
	MapperState.HasPointer = true;
	MapperState.LastActivity = SDL_GetTicks();

	if (button == SDL_BUTTON_LEFT) {
		MapperState.LeftDown = down;
	} else if (button == SDL_BUTTON_RIGHT) {
		MapperState.RightDown = down;
	}

	SDL_Event event;
	SDL_zero(event);
	event.type = down ? SDL_EVENT_MOUSE_BUTTON_DOWN : SDL_EVENT_MOUSE_BUTTON_UP;
	event.button.x = x;
	event.button.y = y;
	event.button.button = button;
	event.button.down = down;
	event.button.clicks = 1;
	sink(event);
}

/// Completes any scheduled synthetic click release immediately at its own coordinates so
/// consecutive clicks stay strictly paired and never inherit stale positions.
void Flush_Pending_Release(void (*sink)(SDL_Event const &))
{
	if (!MapperState.ReleasePending) {
		return;
	}

	MapperState.ReleasePending = false;
	Emit_Button(sink, MapperState.ReleaseX, MapperState.ReleaseY, MapperState.ReleaseButton, false);
}

/// Presses a button at the given point and schedules its release after CLICK_HOLD_MS so the
/// game's per-frame button polling observes the click.
void Emit_Click(void (*sink)(SDL_Event const &), float x, float y, Uint8 button, Uint64 timestamp)
{
	Flush_Pending_Release(sink);
	Emit_Motion(sink, x, y);
	Emit_Button(sink, x, y, button, true);
	Schedule_Release(x, y, button, timestamp + CLICK_HOLD_MS);
}

void On_Finger_Down(SDL_FingerID id, float x, float y, Uint64 timestamp, int width, int height,
	void (*sink)(SDL_Event const &))
{
	(void)width;
	(void)height;

	int const tracked = Tracked_Count();

	// A copy of a tracked contact rather than a new one. Two contacts cannot share a point.
	for (Finger const & finger : MapperState.Fingers) {
		if (finger.Used && Distance(finger.X, finger.Y, x, y) <= DUPLICATE_CONTACT_PX) {
			return;
		}
	}

	// A third contact is ignored.
	if (tracked >= MAX_FINGERS) {
		return;
	}

	Tracked_Add(id, x, y);

	if (tracked == 0) {
		Flush_Pending_Release(sink);
		MapperState.Current = Gesture::Pending;
		MapperState.OriginX = x;
		MapperState.OriginY = y;
		MapperState.Started = timestamp;
		MapperState.SuppressTap = false;

		// Move the cursor immediately, but hold off on any mouse button until the gesture
		// resolves into a tap, drag, long-press right click, or two-finger pan.
		Emit_Motion(sink, x, y);
		return;
	}

	// The second contact takes over as a view pan. Release any drag already in progress;
	// a pending contact has not pressed any button yet so no stray click reaches the game.
	Flush_Pending_Release(sink);
	if (MapperState.LeftDown) {
		Emit_Button(sink, MapperState.PointerX, MapperState.PointerY, SDL_BUTTON_LEFT, false);
	}

	float cx = 0.0f;
	float cy = 0.0f;
	Centroid(cx, cy);
	MapperState.Current = Gesture::Pan;
	MapperState.PanLastX = cx;
	MapperState.PanLastY = cy;
	MapperState.Panning = true;
	Emit_Motion(sink, cx, cy);
}

void On_Finger_Motion(SDL_FingerID id, float x, float y, Uint64 timestamp,
	void (*sink)(SDL_Event const &))
{
	(void)timestamp;

	if (!Tracked(id)) {
		return;
	}

	Tracked_Move(id, x, y);

	switch (MapperState.Current) {
		case Gesture::Done:
			return;

		case Gesture::Pending: {
			float const threshold = Drag_Threshold();

			if (Distance(x, y, MapperState.OriginX, MapperState.OriginY) > threshold) {
				// Past the threshold the contact is a select box or a slider drag: press at
				// the origin so the box starts where the finger landed, then move to x, y.
				Flush_Pending_Release(sink);
				Emit_Motion(sink, MapperState.OriginX, MapperState.OriginY);
				Emit_Button(sink, MapperState.OriginX, MapperState.OriginY, SDL_BUTTON_LEFT, true);
				Emit_Motion(sink, x, y);
				MapperState.Current = Gesture::Drag;
				MapperState.SuppressTap = false;
			}
			return;
		}

		case Gesture::Drag:
			Emit_Motion(sink, x, y);
			return;

		case Gesture::Pan: {
			float cx = 0.0f;
			float cy = 0.0f;
			Centroid(cx, cy);
			MapperState.PanX += (int)std::lround(MapperState.PanLastX - cx);
			MapperState.PanY += (int)std::lround(MapperState.PanLastY - cy);
			MapperState.PanPending = true;
			MapperState.PanLastX = cx;
			MapperState.PanLastY = cy;
			Emit_Motion(sink, cx, cy);
			return;
		}
	}
}

void Reanchor_As_Pending(Uint64 timestamp, SDL_FingerID lifting)
{
	for (Finger const & finger : MapperState.Fingers) {
		if (finger.Used && finger.Id != lifting) {
			MapperState.Current = Gesture::Pending;
			MapperState.OriginX = finger.X;
			MapperState.OriginY = finger.Y;
			MapperState.Started = timestamp;
			// The surviving contact rode a multi-finger gesture, so lifting or holding it
			// must not click.
			MapperState.SuppressTap = true;
			return;
		}
	}
	MapperState.Current = Gesture::Done;
	MapperState.Started = timestamp;
}

void On_Finger_Up(SDL_FingerID id, float x, float y, Uint64 timestamp, bool canceled,
	void (*sink)(SDL_Event const &))
{
	if (!Tracked(id)) {
		return;
	}

	int const remaining = Tracked_Count() - 1;

	switch (MapperState.Current) {
		case Gesture::Done:
			return;

		case Gesture::Pending: {
			Uint64 const elapsed = timestamp >= MapperState.Started ? timestamp - MapperState.Started : 0;
			bool const suppressed = MapperState.SuppressTap;
			MapperState.SuppressTap = false;
			MapperState.Current = Gesture::Done;

			if (suppressed || canceled) {
				return;
			}

			if (Distance(x, y, MapperState.OriginX, MapperState.OriginY) <= Drag_Threshold()) {
				if (elapsed >= LONG_PRESS_MS) {
					// Pure right click with no preceding left press.
					Emit_Click(sink, MapperState.OriginX, MapperState.OriginY, SDL_BUTTON_RIGHT, timestamp);
				} else {
					Emit_Click(sink, MapperState.OriginX, MapperState.OriginY, SDL_BUTTON_LEFT, timestamp);
				}
			} else {
				// If a contact jumped past the drag threshold without an intervening motion
				// event, complete a clean drag rather than dropping it.
				Flush_Pending_Release(sink);
				Emit_Motion(sink, MapperState.OriginX, MapperState.OriginY);
				Emit_Button(sink, MapperState.OriginX, MapperState.OriginY, SDL_BUTTON_LEFT, true);
				Emit_Motion(sink, x, y);
				Emit_Button(sink, x, y, SDL_BUTTON_LEFT, false);
			}
			return;
		}

		case Gesture::Drag:
			if (remaining == 0) {
				MapperState.Current = Gesture::Done;
			} else {
				Reanchor_As_Pending(timestamp, id);
			}
			// The band box ends where the finger lifted, not at its last move.
			Emit_Motion(sink, x, y);
			if (MapperState.LeftDown) {
				Emit_Button(sink, x, y, SDL_BUTTON_LEFT, false);
			}
			return;

		case Gesture::Pan:
			if (remaining == 0) {
				MapperState.Current = Gesture::Done;
				MapperState.Panning = false;
			} else {
				Reanchor_As_Pending(timestamp, id);
			}
			return;
	}
}

} // namespace


void Touch_Reset(void)
{
	// A contact stream can end without a lift, so a button that is still down is scheduled to
	// come up on the next pass rather than left down for the rest of the session.
	bool const release = MapperState.LeftDown || MapperState.RightDown;
	Uint8 const button = MapperState.RightDown ? SDL_BUTTON_RIGHT : SDL_BUTTON_LEFT;
	float const x = MapperState.PointerX;
	float const y = MapperState.PointerY;
	float const display_scale = MapperState.DisplayScale;

	MapperState = Mapper();
	MapperState.DisplayScale = display_scale;

	if (release) {
		MapperState.ReleasePending = true;
		MapperState.ReleaseButton = button;
		MapperState.ReleaseX = x;
		MapperState.ReleaseY = y;
		MapperState.ReleaseAt = 0;
	}
}

void Touch_Handle_Event(Uint32 type, SDL_FingerID fingerid, float x, float y,
	Uint64 timestamp, int width, int height, float display_scale, void (*sink)(SDL_Event const &))
{
	if (sink == nullptr || width <= 0 || height <= 0) {
		return;
	}

	if (display_scale > 0.0f) {
		MapperState.DisplayScale = display_scale;
	}

	if (MapperState.IgnoringContacts) {
		return;
	}

	float const px = x * (float)width;
	float const py = y * (float)height;

	switch (type) {
		case SDL_EVENT_FINGER_DOWN:
			On_Finger_Down(fingerid, px, py, timestamp, width, height, sink);
			break;

		case SDL_EVENT_FINGER_MOTION:
			On_Finger_Motion(fingerid, px, py, timestamp, sink);
			break;

		case SDL_EVENT_FINGER_UP:
			On_Finger_Up(fingerid, px, py, timestamp, false, sink);
			Tracked_Remove(fingerid);
			break;

		case SDL_EVENT_FINGER_CANCELED:
			On_Finger_Up(fingerid, px, py, timestamp, true, sink);
			Tracked_Remove(fingerid);
			break;

		default:
			break;
	}
}

void Touch_Tick(Uint64 timestamp, void (*sink)(SDL_Event const &))
{
	if (sink == nullptr) {
		return;
	}

	if (MapperState.ReleasePending && timestamp >= MapperState.ReleaseAt) {
		Flush_Pending_Release(sink);
	}

	// Fire a pure right click as soon as a lone still contact reaches LONG_PRESS_MS, giving
	// immediate feedback (such as pausing or cancelling production on the sidebar) with no
	// preceding left press.
	if (MapperState.Current == Gesture::Pending && Tracked_Count() == 1 && !MapperState.SuppressTap) {
		if (timestamp >= MapperState.Started && timestamp - MapperState.Started >= LONG_PRESS_MS) {
			MapperState.Current = Gesture::Done;
			Emit_Click(sink, MapperState.OriginX, MapperState.OriginY, SDL_BUTTON_RIGHT, timestamp);
		}
	}
}

bool Touch_Take_Pan(TouchPan & pan)
{
	if (!MapperState.PanPending) {
		return(false);
	}

	pan.X = MapperState.PanX;
	pan.Y = MapperState.PanY;
	MapperState.PanX = 0;
	MapperState.PanY = 0;
	MapperState.PanPending = false;
	return(true);
}


void Touch_Add_Pan(int dx, int dy)
{
	if (dx == 0 && dy == 0) {
		return;
	}

	MapperState.PanX += dx;
	MapperState.PanY += dy;
	MapperState.PanPending = true;
}


void Touch_Ignore_Contacts(bool ignore)
{
	if (ignore == MapperState.IgnoringContacts) {
		return;
	}

	// Preserve any pan already queued for this frame (for example from a pen stroke
	// that ended in the same pump pass) and the last reported touch pointer position.
	int const panx = MapperState.PanX;
	int const pany = MapperState.PanY;
	bool const panpending = MapperState.PanPending;
	float const pointerx = MapperState.PointerX;
	float const pointery = MapperState.PointerY;
	bool const haspointer = MapperState.HasPointer;
	Uint64 const lastactivity = MapperState.LastActivity;

	Touch_Reset();
	MapperState.IgnoringContacts = ignore;
	MapperState.PanX = panx;
	MapperState.PanY = pany;
	MapperState.PanPending = panpending;
	MapperState.PointerX = pointerx;
	MapperState.PointerY = pointery;
	MapperState.HasPointer = haspointer;
	MapperState.LastActivity = lastactivity;
}

bool Touch_Pan_Active(void)
{
	return(MapperState.Panning);
}

bool Touch_Pointer_Position(int & x, int & y)
{
	if (!MapperState.HasPointer) {
		return(false);
	}

	x = (int)std::lround(MapperState.PointerX);
	y = (int)std::lround(MapperState.PointerY);
	return(true);
}

Uint64 Touch_Last_Activity(void)
{
	return(MapperState.LastActivity);
}

bool Touch_Button_Down(Uint8 button)
{
	if (button == SDL_BUTTON_LEFT) {
		return(MapperState.LeftDown);
	}
	if (button == SDL_BUTTON_RIGHT) {
		return(MapperState.RightDown);
	}
	return(false);
}
