/*******************************************************************************
 *                                O P E N  T S
 *******************************************************************************
 * SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright 2026 OpenTS contributors
 *
 * See LICENSE.md for applicable additional terms and warranty disclaimers.
 ******************************************************************************/

// The engine's side of the presenter. The game draws its frame into the visible surface
// as it always has; this decides when that frame reaches the screen and where in the
// window it lands, and hands it to the renderer behind video.h.

#include "always.h"

#include "video.h"

#include "movies.h"

#include "_surface.h"
#include "_ui.h"
#include "_xmouse.h"
#include "bgfxbackend.h"
#include "dbgprint.h"
#include "dsurface.h"
#include "globals.h"
#include "goptions.h"
#include "misc.h"
#include "sdl/penmap.h"
#include "sdl/sdlwindow.h"
#include "sdl/touchmap.h"
#include "surface.h"
#include "ui/uishell.h"
#include "videodirty.h"
#include "wwmouse.h"

#include <cstdint>
#include <cstdlib>
#include <utility>
#include <vector>


/*
 * The size of the frame the game renders into. It is not tied to the window, which may be
 * any size, nor to the desktop, whose mode the game no longer changes.
 */
int VideoModeWidth = 0;
int VideoModeHeight = 0;

/*
 * Is the game running in a framed, resizable window rather than in a borderless one
 * covering the whole screen? The display mode is never changed either way.
 */
bool WindowedMode = false;

static bool _Initialized = false;
static void * _BackendWindow = nullptr;
static VideoScaleInfo _ScaleInfo;

static VideoDirtyStateClass _Dirty;

static unsigned int _LastPresentTime = 0;
static unsigned int _PresentInterval = 16;

static unsigned int _PresentsThisSecond = 0;
static unsigned int _PresentsLastSecond = 0;
static unsigned int _PresentSecondStart = 0;

// A window that repaints itself can start a present inside the engine's own; the inner one is
// skipped. A resize that arrives during a present waits for it to finish.
static bool _Presenting = false;
static bool _ResizePending = false;
static int _PendingWidth = 0;
static int _PendingHeight = 0;

static std::uint64_t _PresentCount = 0;
static std::uint64_t _FrameUploadCount = 0;

#if defined(__ANDROID__)
static unsigned int _UploadedCursorGeneration = 0;
static bool _LastPenCursorDrawn = false;

static bool Should_Draw_Pen_Cursor(void)
{
	return(ScenarioActive && !Movie_Is_Playing() && !UIShell.Screen_Shown()
		&& Pen_Cursor_Visible() && Pen_Last_Activity() >= Touch_Last_Activity()
		&& MouseCursor != NULL && MouseCursor->Get_Mouse_State() >= 0);
}
#endif


static void Refresh_Mouse_Pointer(void)
{
	Refresh_Window_Arrow();
	if (MouseCursor != NULL) {
		((WWMouseClass *)MouseCursor)->Refresh_Pointer_Scale();
	}
}


/// <summary>
/// Works out the shortest sensible gap between presents from the display's refresh rate.
/// </summary>
static void Update_Present_Interval(int refreshrate)
{
	if (refreshrate <= 1) {
		refreshrate = 60;
	}

	_PresentInterval = (unsigned int)(1000 / refreshrate);
	if (_PresentInterval < 3) {
		_PresentInterval = 3;
	}
	if (_PresentInterval > 100) {
		_PresentInterval = 100;
	}
}


/// <summary>
/// Works out where the game's frame sits inside the window.
/// The frame keeps its shape, so it is grown by whichever of the two axes runs out first
/// and centered in what is left over.
/// </summary>
// The zoom steps, and the smallest frame the battle interface is authored for. A larger
// zoom divides the panel further, so the frame shrinks until it reaches that size.
constexpr int VIDEO_ZOOM_STEP = 100;
constexpr int VIDEO_MIN_FRAME_WIDTH = 640;
constexpr int VIDEO_MIN_FRAME_HEIGHT = 400;
constexpr int VIDEO_MAX_ZOOM = 500;


static void Video_Panel_Size(int & width, int & height)
{
	width = _ScaleInfo.DrawableWidth;
	height = _ScaleInfo.DrawableHeight;

	if (width <= 0 || height <= 0) {
		Main_Window_Screen_Size(width, height);
	}
}


/// <summary>
/// The largest zoom the panel allows before the frame reaches its smallest size.
/// </summary>
static int Video_Largest_Zoom(void)
{
	int panelwidth = 0;
	int panelheight = 0;
	Video_Panel_Size(panelwidth, panelheight);

	if (panelwidth <= 0 || panelheight <= 0) {
		return(VIDEO_MAX_ZOOM);
	}

	int largest = panelwidth * 100 / VIDEO_MIN_FRAME_WIDTH;
	int const byheight = panelheight * 100 / VIDEO_MIN_FRAME_HEIGHT;
	if (byheight < largest) {
		largest = byheight;
	}

	largest = (largest / VIDEO_ZOOM_STEP) * VIDEO_ZOOM_STEP;
	if (largest < 100) {
		largest = 100;
	}
	if (largest > VIDEO_MAX_ZOOM) {
		largest = VIDEO_MAX_ZOOM;
	}

	return(largest);
}


int Video_Largest_Zoom_Percent(void)
{
	return(Video_Largest_Zoom());
}


/// <summary>
/// The battle zoom in effect, in percent of the panel.
/// Zero asks for the closest view the frame size allows, which is the size the battle
/// interface was drawn for.
/// </summary>
/// <returns>int; One of the offered steps, never below 100.</returns>
int Video_Zoom_Percent(void)
{
	int const largest = Video_Largest_Zoom();
	int zoom = Options.ZoomPercent;

	if (zoom <= 0) {
		zoom = largest;
	}
	if (zoom < 100) {
		zoom = 100;
	}
	if (zoom > largest) {
		zoom = largest;
	}

	return(zoom);
}


/// <summary>
/// The frame a battle renders at for the current zoom.
/// The whole frame is drawn at the panel size divided by the zoom, then scaled back up, so a
/// larger zoom shows fewer, bigger pixels.
/// </summary>
void Video_Zoom_Frame_For(int percent, int & width, int & height)
{
	int panelwidth = 0;
	int panelheight = 0;
	Video_Panel_Size(panelwidth, panelheight);

	if (panelwidth <= 0 || panelheight <= 0) {
		panelwidth = VIDEO_MIN_FRAME_WIDTH;
		panelheight = VIDEO_MIN_FRAME_HEIGHT;
	}

	int zoom = percent;

	if (zoom <= 0) {
		zoom = Video_Largest_Zoom();
	}
	if (zoom < 100) {
		zoom = 100;
	}
	if (zoom > VIDEO_MAX_ZOOM) {
		zoom = VIDEO_MAX_ZOOM;
	}
	width = panelwidth * 100 / zoom;
	height = panelheight * 100 / zoom;

	if (width < VIDEO_MIN_FRAME_WIDTH) {
		width = VIDEO_MIN_FRAME_WIDTH;
	}
	if (height < VIDEO_MIN_FRAME_HEIGHT) {
		height = VIDEO_MIN_FRAME_HEIGHT;
	}
}


void Video_Zoom_Frame_Size(int & width, int & height)
{
	Video_Zoom_Frame_For(Options.ZoomPercent, width, height);
}


static void Update_Scale_Info(void)
{
	_ScaleInfo.GameWidth = VideoModeWidth;
	_ScaleInfo.GameHeight = VideoModeHeight;

	if (_ScaleInfo.GameWidth <= 0 || _ScaleInfo.GameHeight <= 0 || _ScaleInfo.DrawableWidth <= 0 || _ScaleInfo.DrawableHeight <= 0) {
		_ScaleInfo.DestX = 0;
		_ScaleInfo.DestY = 0;
		_ScaleInfo.DestWidth = _ScaleInfo.DrawableWidth;
		_ScaleInfo.DestHeight = _ScaleInfo.DrawableHeight;
		_ScaleInfo.ScaleX = 1.0f;
		_ScaleInfo.ScaleY = 1.0f;
		return;
	}

	double scalex = (double)_ScaleInfo.DrawableWidth / (double)_ScaleInfo.GameWidth;
	double scaley = (double)_ScaleInfo.DrawableHeight / (double)_ScaleInfo.GameHeight;
	double scale = (scalex < scaley) ? scalex : scaley;


	_ScaleInfo.DestWidth = (int)((double)_ScaleInfo.GameWidth * scale);
	_ScaleInfo.DestHeight = (int)((double)_ScaleInfo.GameHeight * scale);
	_ScaleInfo.DestX = (_ScaleInfo.DrawableWidth - _ScaleInfo.DestWidth) / 2;
	_ScaleInfo.DestY = (_ScaleInfo.DrawableHeight - _ScaleInfo.DestHeight) / 2;
	_ScaleInfo.ScaleX = (float)((double)_ScaleInfo.DestWidth / (double)_ScaleInfo.GameWidth);
	_ScaleInfo.ScaleY = (float)((double)_ScaleInfo.DestHeight / (double)_ScaleInfo.GameHeight);
}


/// <summary>
/// Converts the configured filter into the one the renderer names.
/// </summary>
static BackendScaleMode Backend_Scale_Mode(void)
{
	switch (Options.ScaleMode) {
		case VIDEO_SCALE_LINEAR:
			return(BACKEND_SCALE_LINEAR);

		case VIDEO_SCALE_NEAREST:
			return(BACKEND_SCALE_NEAREST);

		default:
			return(BACKEND_SCALE_PIXELART);
	}
}


/// <summary>
/// Starts the presenter on the game's window.
/// </summary>
/// <param name="window">The native window whose drawable area receives the frame.</param>
/// <param name="drawablewidth">The drawable area's width in physical pixels.</param>
/// <param name="drawableheight">The drawable area's height in physical pixels.</param>
/// <param name="refreshrate">The display refresh rate in hertz, or zero when unknown.</param>
/// <returns>bool; Did the presenter start? A false return is fatal to the game.</returns>
bool Video_Init(NativeWindow const & window, int drawablewidth, int drawableheight, int refreshrate)
{
	if (_Initialized) {
		return(true);
	}

	if (window.Handle == nullptr || drawablewidth <= 0 || drawableheight <= 0) {
		return(false);
	}

	_ScaleInfo.DrawableWidth = drawablewidth;
	_ScaleInfo.DrawableHeight = drawableheight;

	BackendRenderer renderer = (BackendRenderer)Options.Renderer;
	if (!Backend_Init(window, drawablewidth, drawableheight, renderer, Options.VSync)) {
		return(false);
	}

	_BackendWindow = window.Handle;

	DebugString("Video: renderer is %s\n", Backend_Renderer_Name());

	_Initialized = true;

	if (!Backend_Set_Frame_Size(VideoModeWidth, VideoModeHeight)) {
		Backend_Shutdown();
		_Initialized = false;
		return(false);
	}

	Update_Scale_Info();
	Refresh_Mouse_Pointer();
	Update_Present_Interval(refreshrate);
	return(true);
}


/// <summary>
/// Stops the presenter and releases the renderer.
/// </summary>
void Video_Shutdown(void)
{
	if (!_Initialized) {
		return;
	}

	Backend_Shutdown();
	_Initialized = false;
#if defined(__ANDROID__)
	_UploadedCursorGeneration = 0;
	_LastPenCursorDrawn = false;
#endif
	_Dirty.Reset();
	_ResizePending = false;
	_PresentsThisSecond = 0;
	_PresentsLastSecond = 0;
	_PresentSecondStart = 0;
	_PresentCount = 0;
	_FrameUploadCount = 0;
}


void Video_Frame_Size(int width, int height, int & framewidth, int & frameheight)
{
#if defined(__APPLE__)
	// The chosen size is the window. Half of it is still a mode, so the picture stays coarse in that window.
	int const halfwidth = width / 2;
	int const halfheight = height / 2;
	if (halfwidth >= 640 && halfheight >= 400) {
		framewidth = halfwidth;
		frameheight = halfheight;
		return;
	}
#endif
	framewidth = width;
	frameheight = height;
}


/// <summary>
/// Puts the frame on screen again under the current settings.
/// The settings file is read after the presenter is running, so the view it describes has to
/// be recomputed once they arrive.
/// </summary>
void Video_Refresh_View(void)
{
	if (!_Initialized) {
		return;
	}

	Update_Scale_Info();
	Refresh_Mouse_Pointer();
	UIShell.On_Video_Change();
	_Dirty.Invalidate_Frame();
}


/// <summary>
/// Moves the game to a different render resolution.
/// The caller replaces the surfaces afterwards; this only resizes what the frame is
/// presented from and leaves the previous mode untouched when it fails.
/// </summary>
/// <param name="width">The new frame width.</param>
/// <param name="height">The new frame height.</param>
/// <returns>bool; Was the mode changed?</returns>
bool Video_Set_Mode(int width, int height)
{
	if (!_Initialized || width <= 0 || height <= 0) {
		return(false);
	}

	if (!Backend_Set_Frame_Size(width, height)) {
		return(false);
	}

	VideoModeWidth = width;
	VideoModeHeight = height;

	Update_Scale_Info();
	Refresh_Mouse_Pointer();
	UIShell.On_Video_Change();
	_Dirty.Invalidate_Frame();
	return(true);
}


/// <summary>
/// Tells the presenter the drawable area changed size.
/// </summary>
void Video_On_Resize(int drawablewidth, int drawableheight)
{
	if (!_Initialized || drawablewidth <= 0 || drawableheight <= 0) {
		return;
	}

	if (_Presenting) {
		_ResizePending = true;
		_PendingWidth = drawablewidth;
		_PendingHeight = drawableheight;
		DebugString("Video: resize to %dx%d deferred past the present under way\n", drawablewidth, drawableheight);
		return;
	}

	_ScaleInfo.DrawableWidth = drawablewidth;
	_ScaleInfo.DrawableHeight = drawableheight;
	Backend_On_Resize(drawablewidth, drawableheight);
	Update_Scale_Info();
	Refresh_Mouse_Pointer();
	UIShell.On_Video_Change();
	Video_Mark_Overlay_Dirty();
}


/// <summary>
/// Sets the refresh rate used to pace presentation.
/// </summary>
void Video_On_Surface_Restored(void)
{
	if (!_Initialized) {
		return;
	}

	/*
	 * Android hands the game a different window when it comes back from the task switcher,
	 * and the backend keeps the old one until it is started again, so the presenter is shut
	 * down and rebuilt on the window that is current now.
	 */
	NativeWindow window = Main_Window_Native();
	int drawablewidth = 0;
	int drawableheight = 0;
	Main_Window_Drawable_Size(drawablewidth, drawableheight);

	if (window.Handle == nullptr || drawablewidth <= 0 || drawableheight <= 0) {
		return;
	}

	// The window is the same one the backend was built on, so the surface is merely stale and
	// the interface keeps its pictures.
	if (window.Handle == _BackendWindow) {
		Backend_On_Resize(drawablewidth, drawableheight);
		Update_Scale_Info();
		Refresh_Mouse_Pointer();
		UIShell.On_Video_Change();
		Video_Mark_Overlay_Dirty();
		_Dirty.Invalidate_Frame();
		return;
	}

	Backend_Shutdown();
	_Initialized = false;
#if defined(__ANDROID__)
	_UploadedCursorGeneration = 0;
	_LastPenCursorDrawn = false;
#endif

	if (!Video_Init(window, drawablewidth, drawableheight, Main_Window_Refresh_Rate())) {
		return;
	}

	Backend_Set_Frame_Size(VideoModeWidth, VideoModeHeight);
	UIShell.On_Renderer_Restart();
	UIShell.On_Video_Change();
	Video_Mark_Overlay_Dirty();
	_Dirty.Invalidate_Frame();
}


void Video_Set_Refresh_Rate(int refreshrate)
{
	if (!_Initialized) {
		return;
	}

	Update_Present_Interval(refreshrate);
	Video_Mark_Overlay_Dirty();
}


/// <summary>
/// Records that the visible surface has been drawn to since the last present.
/// </summary>
void Video_Mark_Dirty(void)
{
	_Dirty.Mark_Game();
}


/// <summary>
/// Records that the UI overlay has changed since the last present.
/// </summary>
void Video_Mark_Overlay_Dirty(void)
{
	_Dirty.Mark_Overlay();
}


static void Present(void)
{
	if (!_Initialized || _Presenting || VisibleSurface == NULL) {
		return;
	}

	if (Main_Window_Minimized()) {
		return;
	}

	VideoDirtySnapshotType snapshot = _Dirty.Consume();

	DSurface * surface = (DSurface *)VisibleSurface;
	void * pixels = snapshot.Upload ? surface->Get_Buffer() : NULL;
	if (snapshot.Upload && pixels == NULL) {
		_Dirty.Restore(snapshot);
		return;
	}

	_LastPresentTime = timeGetTime();

	_Presenting = true;
	bool presented = Backend_Present(pixels, surface->Stride(), _ScaleInfo.DestX, _ScaleInfo.DestY, _ScaleInfo.DestWidth, _ScaleInfo.DestHeight, Backend_Scale_Mode());
	if (presented) {
		if (snapshot.Upload) {
			_Dirty.Upload_Completed();
			_FrameUploadCount++;
		}
#if defined(__ANDROID__)
		bool const battle_active = ScenarioActive && !Movie_Is_Playing() && !UIShell.Screen_Shown();
		Main_Window_Set_Suppress_Stylus_Pointer(battle_active);
		bool const draw_cursor = Should_Draw_Pen_Cursor();
		_LastPenCursorDrawn = draw_cursor;
		if (draw_cursor) {
			unsigned int const * cursor_pixels = NULL;
			int cursor_w = 0;
			int cursor_h = 0;
			int cursor_hx = 0;
			int cursor_hy = 0;
			unsigned int cursor_gen = 0;
			if (((WWMouseClass *)MouseCursor)->Get_Overlay_Cursor(
					cursor_pixels, cursor_w, cursor_h, cursor_hx, cursor_hy, cursor_gen)) {
				if (cursor_gen != _UploadedCursorGeneration) {
					Backend_Set_Overlay_Cursor(cursor_pixels, cursor_w, cursor_h, cursor_hx, cursor_hy);
					_UploadedCursorGeneration = cursor_gen;
				}
				int cursor_x = 0;
				int cursor_y = 0;
				if (Pen_Pointer_Position(cursor_x, cursor_y)) {
					Backend_Draw_Overlay_Cursor(cursor_x, cursor_y);
				}
			}
		}
#endif
		UIShell.Render_Overlay();
	}
	Backend_End_Frame();
	_Presenting = false;

	if (presented) {
		if (_LastPresentTime - _PresentSecondStart >= 1000) {
			_PresentsLastSecond = _PresentsThisSecond;
			_PresentsThisSecond = 0;
			_PresentSecondStart = _LastPresentTime;
		}
		_PresentsThisSecond++;
		_PresentCount++;
	} else {
		_Dirty.Restore(snapshot);
		DebugString("Video: present refused, marks kept\n");
	}

	if (_ResizePending) {
		_ResizePending = false;
		Video_On_Resize(_PendingWidth, _PendingHeight);
	}
}


void Video_Present(void)
{
	_Dirty.Mark_Game();
	Present();
}


/// <summary>
/// Puts the visible surface on the screen if it or the UI overlay has changed and a display
/// refresh has passed since the last present.
/// A skipped present keeps the changes marked, so the next present shows the newest content.
/// This never waits: the game loop is not paced by presentation.
/// </summary>
void Video_Present_If_Dirty(void)
{
#if defined(__ANDROID__)
	bool const battle_active = ScenarioActive && !Movie_Is_Playing() && !UIShell.Screen_Shown();
	Main_Window_Set_Suppress_Stylus_Pointer(battle_active);
	bool const want_cursor = Should_Draw_Pen_Cursor();
	if (want_cursor != _LastPenCursorDrawn) {
		_Dirty.Mark_Overlay();
	} else if (want_cursor && MouseCursor != NULL) {
		unsigned int const * cursor_pixels = NULL;
		int cursor_w = 0;
		int cursor_h = 0;
		int cursor_hx = 0;
		int cursor_hy = 0;
		unsigned int cursor_gen = 0;
		if (((WWMouseClass *)MouseCursor)->Get_Overlay_Cursor(
				cursor_pixels, cursor_w, cursor_h, cursor_hx, cursor_hy, cursor_gen)
			&& cursor_gen != _UploadedCursorGeneration) {
			_Dirty.Mark_Overlay();
		}
	}
#endif

	if (!_Dirty.Is_Dirty()) {
		return;
	}

	unsigned int now = timeGetTime();
	if ((now - _LastPresentTime) < _PresentInterval) {
		return;
	}

	Present();
}


void Video_Present_Now(void)
{
	if (!_Dirty.Is_Dirty()) {
		return;
	}

	Present();
}


/// <summary>
/// Reports where the game's frame is drawn inside the window.
/// </summary>
VideoScaleInfo const & Video_Get_Scale_Info(void)
{
	return(_ScaleInfo);
}


unsigned int Video_Presents_Per_Second(void)
{
	return(_PresentsLastSecond);
}


unsigned int Video_Present_Interval(void)
{
	return(_PresentInterval);
}


std::uint64_t Video_Present_Count(void)
{
	return(_PresentCount);
}


std::uint64_t Video_Frame_Upload_Count(void)
{
	return(_FrameUploadCount);
}


/// <summary>
/// Collects the primary display's mode sizes within the given bounds, smallest first.
/// </summary>
/// <param name="minwidth">The narrowest mode to report.</param>
/// <param name="minheight">The shortest mode to report.</param>
/// <param name="maxwidth">The widest mode to report.</param>
/// <param name="maxheight">The tallest mode to report.</param>
/// <returns>A caller owned array of width and height pairs ending in a zero pair, or NULL
/// when nothing matched.</returns>
int * EnumDisplayModes(int minwidth, int minheight, int maxwidth, int maxheight)
{
	std::vector<std::pair<int, int>> sizes = Main_Window_Fullscreen_Sizes();
	std::erase_if(sizes, [&](std::pair<int, int> const & size) {
		return(size.first < minwidth || size.first > maxwidth || size.second < minheight || size.second > maxheight);
	});

	if (sizes.empty()) {
		return(NULL);
	}

	int * modes = new int[(sizes.size() + 1) * 2];
	for (size_t index = 0; index < sizes.size(); index++) {
		modes[index * 2] = sizes[index].first;
		modes[index * 2 + 1] = sizes[index].second;
	}
	modes[sizes.size() * 2] = 0;
	modes[sizes.size() * 2 + 1] = 0;
	return(modes);
}
