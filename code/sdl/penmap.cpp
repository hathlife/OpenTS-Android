/*******************************************************************************
 *                                O P E N T S
 *******************************************************************************
 * SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright 2026 OpenTS contributors
 *
 * See LICENSE.md for applicable additional terms and warranty disclaimers.
 ******************************************************************************/

#include "always.h"

#include "sdl/penmap.h"

#include "dbgprint.h"
#include "sdl/touchmap.h"

#if defined(__ANDROID__)
#include <jni.h>
#endif

#include <atomic>
#include <cmath>

namespace
{

/// A pan sample older than this starts a new gesture rather than dragging the view across
/// whatever distance the pointer covered while the pen was still.
constexpr Uint64 PAN_SAMPLE_MS = 250;

/// A double click arms panning for this long, and every assist pan extends it, so a run of
/// pans needs one double click and a pause or leaving proximity hands the pen back to clicking.
constexpr Uint64 ASSIST_WINDOW_MS = 5000;

/// Diameter in density-independent pixels (dp) of the circular tap dead zone centered at
/// touchdown. Tip movement inside this circle (radius = 4 dp) never starts a box-select drag.
constexpr float TAP_DEADZONE_DIAMETER_DP = 8.0f;
constexpr float TAP_DEADZONE_RADIUS_DP = TAP_DEADZONE_DIAMETER_DP * 0.5f;

/// Minimum dead-zone radius in window coordinates when display scale is unavailable.
constexpr float MIN_DEADZONE_RADIUS_PX = 4.0f;

/// A press held still this long means the right button.
constexpr Uint64 LONG_PRESS_MS = 400;

/// A synthesized click stays pressed this long so frame-polled button checks observe it,
/// while staying short enough that hover motion resumes crisply after a tap.
constexpr Uint64 CLICK_HOLD_MS = 60;

struct Pen
{
	SDL_PenID Id = 0;
	bool Proximity = false;
	bool Contact = false;
	bool Eraser = false;
	Uint8 SideButtons = 0;
	bool PanOnly = false;
	bool PanFromAssist = false;

	// Pan sampling and sub-pixel carry in drawable pixels.
	Uint64 SampleAt = 0;
	float SampleX = 0.0f;
	float SampleY = 0.0f;
	float PanCarryX = 0.0f;
	float PanCarryY = 0.0f;
	Uint64 AssistUntil = 0;

	// The contact the tip makes, and the mouse events it has meant so far.
	float DownX = 0.0f;
	float DownY = 0.0f;
	float LastX = 0.0f;
	float LastY = 0.0f;
	float PixelDensity = 1.0f;
	float DisplayScale = 1.0f;
	Uint64 DownAt = 0;
	bool Pressed = false;
	bool Consumed = false;

	// Synthetic pointer and button state exposed to Main_Window_Cursor_Position / Key_Down.
	float PointerX = 0.0f;
	float PointerY = 0.0f;
	bool HasPointer = false;
	bool CursorSuppressed = false;
	Uint64 LastActivity = 0;
	bool LeftDown = false;
	bool RightDown = false;

	// Scheduled release for synthesized clicks. Hover motion while a synthetic click is held
	// is deferred until after release so lifting and moving the pen never starts a rubber band.
	bool ReleasePending = false;
	Uint8 ReleaseButton = 0;
	float ReleaseX = 0.0f;
	float ReleaseY = 0.0f;
	Uint64 ReleaseAt = 0;
	bool HasDeferredHover = false;
	float DeferredHoverX = 0.0f;
	float DeferredHoverY = 0.0f;

	void (*Sink)(SDL_Event const &) = nullptr;
};

Pen State;
std::atomic<Uint32> PendingAssistRequests{ 0 };


float Effective_Density(float density)
{
	return(density > 0.0f ? density : 1.0f);
}


/// <summary>
/// Computes the radius (in window coordinates) of the 8 dp diameter circular tap dead zone.
/// </summary>
float Tap_Deadzone_Radius(void)
{
	float const scale = Effective_Density(State.DisplayScale) / Effective_Density(State.PixelDensity);
	float const radius = TAP_DEADZONE_RADIUS_DP * scale;
	return(radius > MIN_DEADZONE_RADIUS_PX ? radius : MIN_DEADZONE_RADIUS_PX);
}


bool Side_Held(void)
{
	return(State.SideButtons != 0);
}


void Record_Pointer(float x, float y)
{
	State.LastX = x;
	State.LastY = y;
	State.PointerX = x * State.PixelDensity;
	State.PointerY = y * State.PixelDensity;
	State.HasPointer = true;
	State.LastActivity = SDL_GetTicks();
}


/// <summary>Sends one synthetic mouse button event at the given window position.</summary>
void Emit_Button(bool down, Uint8 button, float x, float y)
{
	Record_Pointer(x, y);
	if (button == SDL_BUTTON_LEFT) {
		State.LeftDown = down;
	} else if (button == SDL_BUTTON_RIGHT) {
		State.RightDown = down;
	}

	if (State.Sink == nullptr) {
		return;
	}

	SDL_Event event;
	SDL_zero(event);
	event.type = down ? SDL_EVENT_MOUSE_BUTTON_DOWN : SDL_EVENT_MOUSE_BUTTON_UP;
	event.button.which = SDL_PEN_MOUSEID;
	event.button.button = button;
	event.button.down = down;
	event.button.clicks = 1;
	event.button.x = x;
	event.button.y = y;
	State.Sink(event);
}


/// <summary>Sends one synthetic mouse motion event, which also moves the game's cursor.</summary>
void Emit_Motion(float x, float y)
{
	Record_Pointer(x, y);

	if (State.Sink == nullptr) {
		return;
	}

	SDL_Event event;
	SDL_zero(event);
	event.type = SDL_EVENT_MOUSE_MOTION;
	event.motion.which = SDL_PEN_MOUSEID;
	event.motion.x = x;
	event.motion.y = y;
	State.Sink(event);
}


/// <summary>Completes any scheduled click release immediately so presses never overlap.</summary>
void Flush_Pending_Release(bool apply_deferred_hover = false)
{
	if (!State.ReleasePending) {
		return;
	}

	State.ReleasePending = false;
	Emit_Button(false, State.ReleaseButton, State.ReleaseX, State.ReleaseY);

	if (apply_deferred_hover && State.HasDeferredHover && !State.Contact) {
		float const hx = State.DeferredHoverX;
		float const hy = State.DeferredHoverY;
		State.HasDeferredHover = false;
		Emit_Motion(hx, hy);
	} else {
		State.HasDeferredHover = false;
	}
}


/// <summary>
/// Presses a button at the given point and schedules its release after CLICK_HOLD_MS so the
/// game's per-frame button polling can observe the click.
/// </summary>
void Emit_Click(Uint8 button, float x, float y, Uint64 now)
{
	Flush_Pending_Release(false);
	Emit_Motion(x, y);
	Emit_Button(true, button, x, y);

	State.ReleasePending = true;
	State.ReleaseButton = button;
	State.ReleaseX = x;
	State.ReleaseY = y;
	State.ReleaseAt = now + CLICK_HOLD_MS;
	State.HasDeferredHover = false;
}


/// <summary>Forgets where the last pan sample was taken and clears sub-pixel carry.</summary>
void Drop_Sample(void)
{
	State.SampleAt = 0;
	State.PanCarryX = 0.0f;
	State.PanCarryY = 0.0f;
}


/// <summary>Synchronizes touch contact suppression with active pen contact or pan ownership.</summary>
void Update_Touch_Ignore(void)
{
	Touch_Ignore_Contacts(State.Contact || State.PanOnly);
}


/// <summary>Ends the pan gesture, restoring touch contacts when the pen tip is also up.</summary>
void End_Pan(void)
{
	if (!State.PanOnly) {
		return;
	}

	State.PanOnly = false;
	State.PanFromAssist = false;
	Drop_Sample();
	Update_Touch_Ignore();
}


/// <summary>Releases the left button if this contact had pressed it for a drag.</summary>
void Release_Press(float x, float y)
{
	if (State.Pressed) {
		Emit_Button(false, SDL_BUTTON_LEFT, x, y);
		State.Pressed = false;
	}
}


/// <summary>
/// Consumes double-click assist notifications posted from the Android UI thread.
/// An odd number of double clicks toggles pan assist on/off; an active pan stroke keeps going
/// until the pen lifts.
/// </summary>
void Consume_Pending_Assist(Uint64 now)
{
	if (State.AssistUntil != 0 && now > State.AssistUntil) {
		State.AssistUntil = 0;
	}

	Uint32 const requests = PendingAssistRequests.exchange(0, std::memory_order_acquire);
	if (requests == 0) {
		return;
	}

	if ((requests & 1u) != 0) {
		if (State.AssistUntil != 0 && now <= State.AssistUntil) {
			State.AssistUntil = 0;
			if (State.PanOnly && State.PanFromAssist && !State.Contact && !Side_Held()) {
				End_Pan();
			}
			DebugString("Pen: a second double click disarmed pan assist.\n");
		} else {
			State.AssistUntil = now + ASSIST_WINDOW_MS;
			DebugString("Pen: a double click armed the next contact to pan.\n");
		}
	}
}


/// <summary>Resets active gesture state while keeping the last known pointer position and sink.</summary>
void Reset_State(bool clear_pending_assist)
{
	if (clear_pending_assist) {
		PendingAssistRequests.store(0, std::memory_order_release);
	}

	Flush_Pending_Release();
	Release_Press(State.LastX, State.LastY);
	State.Contact = false;
	State.PanOnly = false;
	State.PanFromAssist = false;
	Drop_Sample();
	Touch_Ignore_Contacts(false);

	void (*sink)(SDL_Event const &) = State.Sink;
	float const pointerx = State.PointerX;
	float const pointery = State.PointerY;
	bool const haspointer = State.HasPointer;
	bool const suppressed = State.CursorSuppressed;
	Uint64 const lastactivity = State.LastActivity;
	float const density = State.PixelDensity;
	float const display_scale = State.DisplayScale;

	State = Pen();
	State.Sink = sink;
	State.PointerX = pointerx;
	State.PointerY = pointery;
	State.HasPointer = haspointer;
	State.CursorSuppressed = suppressed;
	State.LastActivity = lastactivity;
	State.PixelDensity = density;
	State.DisplayScale = display_scale;
}

}  // namespace


void Pen_Reset(void)
{
	Reset_State(true);
}


void Pen_Tick(void (*sink)(SDL_Event const &))
{
	State.Sink = sink;
	Uint64 const now = SDL_GetTicks();

	Consume_Pending_Assist(now);

	if (State.ReleasePending && now >= State.ReleaseAt) {
		Flush_Pending_Release(true);
	}

	if (!State.Contact || State.Pressed || State.Consumed || State.PanOnly || State.Eraser) {
		return;
	}

	if (now < State.DownAt || now - State.DownAt < LONG_PRESS_MS) {
		return;
	}

	// A press held still is the right button, which clears the selection.
	Emit_Click(SDL_BUTTON_RIGHT, State.DownX, State.DownY, now);
	State.Consumed = true;
}


bool Pen_Pan_Active(void)
{
	return(State.PanOnly);
}


bool Pen_Cursor_Visible(void)
{
	return(!State.CursorSuppressed && State.HasPointer && (State.Proximity || State.Contact));
}


void Pen_Set_Cursor_Suppressed(bool suppressed)
{
	State.CursorSuppressed = suppressed;
}


bool Pen_Pointer_Position(int & x, int & y)
{
	if (!State.HasPointer) {
		return(false);
	}

	x = (int)std::lround(State.PointerX);
	y = (int)std::lround(State.PointerY);
	return(true);
}


Uint64 Pen_Last_Activity(void)
{
	return(State.LastActivity);
}


bool Pen_Button_Down(Uint8 button)
{
	if (button == SDL_BUTTON_LEFT) {
		return(State.LeftDown);
	}
	if (button == SDL_BUTTON_RIGHT) {
		return(State.RightDown);
	}
	return(false);
}


void Pen_Assist(void)
{
	PendingAssistRequests.fetch_add(1, std::memory_order_release);
}


bool Pen_Handle_Event(SDL_Event const & event, float pixel_density, float display_scale,
	void (*sink)(SDL_Event const &))
{
	State.Sink = sink;
	State.PixelDensity = Effective_Density(pixel_density);
	State.DisplayScale = Effective_Density(display_scale);
	Uint64 const now = SDL_GetTicks();

	Consume_Pending_Assist(now);

	switch (event.type) {
		case SDL_EVENT_PEN_PROXIMITY_IN:
			if (!State.Contact) {
				State.Id = event.pproximity.which;
				State.Proximity = true;
			}
			return(true);

		case SDL_EVENT_PEN_PROXIMITY_OUT:
			if (event.pproximity.which == State.Id) {
				// Leaving proximity ends any active gesture and hands the pen back to clicking,
				// while preserving any fresh Bluetooth double-click queued afterwards.
				Reset_State(false);
			}
			return(true);

		case SDL_EVENT_PEN_BUTTON_DOWN: {
			// In SDL3 pen buttons are 1-based barrel/side buttons (1 is primary side button);
			// the pen tip never sends PEN_BUTTON events.
			if (event.pbutton.button < 1 || event.pbutton.button > 5) {
				return(false);
			}
			if (State.Contact && State.Id != 0 && event.pbutton.which != State.Id) {
				return(true);
			}

			State.Id = event.pbutton.which;
			State.SideButtons |= (Uint8)(1u << (event.pbutton.button - 1));

			// Release any active drag before switching this contact to panning so the left
			// button cannot stay stuck down.
			Flush_Pending_Release();
			Release_Press(event.pbutton.x, event.pbutton.y);

			State.PanOnly = true;
			State.PanFromAssist = false;
			if (State.Contact) {
				State.Consumed = true;
				State.SampleX = event.pbutton.x;
				State.SampleY = event.pbutton.y;
				State.SampleAt = now;
				State.PanCarryX = 0.0f;
				State.PanCarryY = 0.0f;
			} else {
				Drop_Sample();
			}
			Update_Touch_Ignore();
			Emit_Motion(event.pbutton.x, event.pbutton.y);
			return(true);
		}

		case SDL_EVENT_PEN_BUTTON_UP:
			if (event.pbutton.button < 1 || event.pbutton.button > 5) {
				return(false);
			}
			if (State.Id != 0 && event.pbutton.which != State.Id) {
				return(true);
			}
			State.SideButtons &= (Uint8)~(1u << (event.pbutton.button - 1));
			if (!Side_Held() && !State.Contact && !State.PanFromAssist) {
				End_Pan();
			}
			return(true);

		case SDL_EVENT_PEN_DOWN: {
			if (State.Contact && State.Id != 0 && event.ptouch.which != State.Id) {
				return(true);
			}

			Flush_Pending_Release();
			State.Id = event.ptouch.which;
			State.Proximity = true;
			State.Contact = true;
			State.Eraser = event.ptouch.eraser;
			State.DownX = event.ptouch.x;
			State.DownY = event.ptouch.y;
			State.LastX = event.ptouch.x;
			State.LastY = event.ptouch.y;
			State.DownAt = now;
			State.Pressed = false;
			State.Consumed = false;
			State.SampleX = event.ptouch.x;
			State.SampleY = event.ptouch.y;
			State.SampleAt = State.DownAt;
			State.PanCarryX = 0.0f;
			State.PanCarryY = 0.0f;
			Emit_Motion(State.DownX, State.DownY);

			// A double click arms panning for a while, so a run of pans needs one double click.
			if (State.AssistUntil != 0 && State.DownAt <= State.AssistUntil) {
				State.PanOnly = true;
				State.PanFromAssist = true;
				State.Consumed = true;
				DebugString("Pen: the armed contact pans.\n");
			} else if (Side_Held()) {
				State.PanOnly = true;
				State.PanFromAssist = false;
				State.Consumed = true;
			}
			Update_Touch_Ignore();
			return(true);
		}

		case SDL_EVENT_PEN_UP: {
			if (State.Id != 0 && event.ptouch.which != State.Id) {
				return(true);
			}

			State.LastX = event.ptouch.x;
			State.LastY = event.ptouch.y;
			State.Contact = false;

			if (State.PanOnly) {
				bool const from_assist = State.PanFromAssist;
				if (Side_Held()) {
					// Keep panning armed while a barrel button remains held.
					Drop_Sample();
				} else {
					End_Pan();
				}
				// Extend assist only when this pan was triggered by assist, never after a
				// barrel-button pan.
				if (from_assist) {
					State.AssistUntil = now + ASSIST_WINDOW_MS;
				}
			} else if (!State.Consumed) {
				float const dx = event.ptouch.x - State.DownX;
				float const dy = event.ptouch.y - State.DownY;
				float const deadzone = Tap_Deadzone_Radius();

				if (State.Eraser) {
					if (dx * dx + dy * dy <= deadzone * deadzone) {
						Emit_Click(SDL_BUTTON_RIGHT, State.DownX, State.DownY, now);
					}
				} else if (State.Pressed) {
					// The drag ends where the pen lifted, which is what the select box expects.
					Emit_Motion(event.ptouch.x, event.ptouch.y);
					Release_Press(event.ptouch.x, event.ptouch.y);
				} else if (dx * dx + dy * dy <= deadzone * deadzone) {
					// A press that stayed inside the 8 dp diameter circular dead zone is a click
					// at the point it landed, never a box select.
					Emit_Click(SDL_BUTTON_LEFT, State.DownX, State.DownY, now);
				} else {
					// If motion jumped past the dead zone without an intervening PEN_MOTION event,
					// complete a clean drag rather than dropping the gesture.
					Emit_Motion(State.DownX, State.DownY);
					Emit_Button(true, SDL_BUTTON_LEFT, State.DownX, State.DownY);
					Emit_Motion(event.ptouch.x, event.ptouch.y);
					Emit_Button(false, SDL_BUTTON_LEFT, event.ptouch.x, event.ptouch.y);
				}
			}

			State.Eraser = false;
			State.Consumed = false;
			Drop_Sample();
			Update_Touch_Ignore();
			return(true);
		}

		case SDL_EVENT_PEN_MOTION: {
			if (State.Id != 0 && event.pmotion.which != State.Id) {
				return(true);
			}

			float const x = event.pmotion.x;
			float const y = event.pmotion.y;
			State.LastX = x;
			State.LastY = y;

			if (State.PanOnly) {
				if (!State.Contact) {
					return(true);
				}

				float const dx = x - State.SampleX;
				float const dy = y - State.SampleY;

				// A sample only belongs to this gesture while it follows the previous one.
				if (State.SampleAt != 0 && now >= State.SampleAt && now - State.SampleAt <= PAN_SAMPLE_MS) {
					// The view follows the pen the way it follows two fingers: dragging right
					// moves the camera left over the map. Carry sub-pixel movement across events.
					State.PanCarryX += -dx * State.PixelDensity;
					State.PanCarryY += -dy * State.PixelDensity;
					int const stepx = (int)std::trunc(State.PanCarryX);
					int const stepy = (int)std::trunc(State.PanCarryY);
					if (stepx != 0 || stepy != 0) {
						State.PanCarryX -= (float)stepx;
						State.PanCarryY -= (float)stepy;
						Touch_Add_Pan(stepx, stepy);
					}
				} else {
					State.PanCarryX = 0.0f;
					State.PanCarryY = 0.0f;
				}

				State.SampleX = x;
				State.SampleY = y;
				State.SampleAt = now;
				return(true);
			}

			State.Proximity = true;

			if (!State.Contact && State.ReleasePending) {
				// Keep the pointer anchored at the tap point until the synthetic click finishes
				// its hold so moving the hovering pen away right after a tap cannot start a box.
				State.HasDeferredHover = true;
				State.DeferredHoverX = x;
				State.DeferredHoverY = y;
				return(true);
			}

			if (State.Contact && !State.Consumed && !State.Pressed && !State.Eraser) {
				float const dx = x - State.DownX;
				float const dy = y - State.DownY;
				float const deadzone = Tap_Deadzone_Radius();

				// Stay anchored inside the 8 dp diameter circular dead zone so minor tip wobble
				// when selecting a unit never moves off target or starts a box select.
				if (dx * dx + dy * dy <= deadzone * deadzone) {
					return(true);
				}

				Flush_Pending_Release(false);
				Emit_Button(true, SDL_BUTTON_LEFT, State.DownX, State.DownY);
				Emit_Motion(x, y);
				State.Pressed = true;
				return(true);
			}

			// The cursor follows the pen, whether it is dragging or hovering.
			Emit_Motion(x, y);
			return(true);
		}

		default:
			break;
	}

	return(false);
}


#if defined(__ANDROID__)
extern "C" JNIEXPORT void JNICALL Java_net_opents_android_OpenTSActivity_nativePencilAssist(JNIEnv *, jclass)
{
	Pen_Assist();
}
#endif
