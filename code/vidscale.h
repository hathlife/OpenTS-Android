/*******************************************************************************
 *                                O P E N  T S
 *******************************************************************************
 * SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright 2026 OpenTS contributors
 *
 * See LICENSE.md for applicable additional terms and warranty disclaimers.
 ******************************************************************************/

// Conversions between the window's own pixels and the frame the game draws in. The two
// differ whenever the frame is scaled or letterboxed to fit the window, so anything that
// reads a position from the system has to come through here before the game sees it.

#pragma once

#include "point.h"


bool Video_Scaling_Active(void);

void Window_Point_To_Game(Point2D & point);
void Game_Point_To_Window(Point2D & point);

// Converts a distance measured in the window into the same distance in the frame.
void Window_Delta_To_Game(Point2D & delta);
void Window_Delta_To_Game(Point2D & delta, double & remainder_x, double & remainder_y);

void Clamp_To_Game(Point2D & point);
