/**************************************************************************/
/*  ImeCutoutHeader.java                                                  */
/**************************************************************************/
/*                         This file is part of:                          */
/*                             GODOT ENGINE                               */
/*                        https://godotengine.org                         */
/**************************************************************************/
/* Copyright (c) 2014-present Godot Engine contributors (see AUTHORS.md). */
/* Copyright (c) 2007-2014 Juan Linietsky, Ariel Manzur.                  */
/*                                                                        */
/* Permission is hereby granted, free of charge, to any person obtaining  */
/* a copy of this software and associated documentation files (the        */
/* "Software"), to deal in the Software without restriction, including    */
/* without limitation the rights to use, copy, modify, merge, publish,    */
/* distribute, sublicense, and/or sell copies of the Software, and to     */
/* permit persons to whom the Software is furnished to do so, subject to  */
/* the following conditions:                                              */
/*                                                                        */
/* The above copyright notice and this permission notice shall be         */
/* included in all copies or substantial portions of the Software.        */
/*                                                                        */
/* THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND,        */
/* EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF     */
/* MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. */
/* IN NO EVENT SHALL THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY   */
/* CLAIM, DAMAGES OR OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT,   */
/* TORT OR OTHERWISE, ARISING FROM, OUT OF OR IN CONNECTION WITH THE      */
/* SOFTWARE OR THE USE OR OTHER DEALINGS IN THE SOFTWARE.                 */
/**************************************************************************/

package com.godot.game;

import org.godotengine.godot.Godot;
import org.godotengine.godot.input.GodotEditText;

import android.annotation.TargetApi;
import android.graphics.Bitmap;
import android.graphics.PixelFormat;
import android.graphics.Rect;
import android.os.Build;
import android.text.Editable;
import android.text.TextWatcher;
import android.view.Gravity;
import android.view.PixelCopy;
import android.view.SurfaceView;
import android.view.View;
import android.view.ViewTreeObserver;
import android.view.WindowInsets;
import android.view.WindowManager;
import android.view.WindowManager.LayoutParams;
import android.view.inputmethod.InputMethodInfo;
import android.view.inputmethod.InputMethodManager;
import android.widget.ImageView;

/**
 * Narrow workaround for an opaque cutout band drawn by the IME on the
 * Skyline. Mirror only the game's own header into an attached, input-transparent
 * panel. Never capture the keyboard or the composed display.
 */
@TargetApi(35)
final class ImeCutoutHeader implements ViewTreeObserver.OnGlobalLayoutListener, ViewTreeObserver.OnWindowFocusChangeListener, ViewTreeObserver.OnGlobalFocusChangeListener {
	private final GodotApp app;
	private final View decor;
	private final SurfaceView surface;
	private final Rect region = new Rect();
	private final Rect standby = new Rect();
	private final int[] position = new int[2];
	private final Runnable refresh = this::copy;
	private ImageView panel;
	private Bitmap next;
	private Bitmap displayed;
	private final Rect sweep = new Rect();
	private Bitmap[] transition;
	private int backBuffer;
	private final Runnable settle = this::settle;
	private boolean moving;
	private boolean closing;
	private boolean preparing;
	private boolean copying;
	private GodotEditText editor;
	// Android may dismiss the keyboard without moving focus. On the next
	// show request GodotEditText resets its text before calling showSoftInput.
	// Only the notification matters. Never inspect or retain text.
	private final TextWatcher reopen = new TextWatcher() {
		@Override
		public void beforeTextChanged(CharSequence s, int start, int count, int after) {
			if (panel == null && editor != null && editor.hasFocus() && start == 0 && after == 0) {
				update(true);
			}
		}

		@Override
		public void onTextChanged(CharSequence s, int start, int before, int count) {}

		@Override
		public void afterTextChanged(Editable s) {}
	};
	private int generation;

	static ImeCutoutHeader attach(GodotApp app) {
		if (Build.VERSION.SDK_INT != 35 || !"HMD Global".equals(Build.MANUFACTURER) ||
				!"HMD Skyline Business Edition".equals(Build.MODEL) || !"TCT".equals(Build.DEVICE) ||
				!"00WW_2_42J".equals(Build.VERSION.INCREMENTAL)) {
			return null;
		}
		Godot godot = app.getGodot();
		if (app.isDestroyed() || godot == null || godot.getRenderView() == null) {
			return null;
		}
		return new ImeCutoutHeader(app, godot.getRenderView().getView());
	}

	private ImeCutoutHeader(GodotApp app, SurfaceView surface) {
		this.app = app;
		this.surface = surface;
		decor = app.getWindow().getDecorView();
		decor.getViewTreeObserver().addOnGlobalLayoutListener(this);
		decor.getViewTreeObserver().addOnWindowFocusChangeListener(this);
		decor.getViewTreeObserver().addOnGlobalFocusChangeListener(this);
		onGlobalLayout();
	}

	private boolean fullscreen() {
		WindowInsets insets = decor.getRootWindowInsets();
		if (insets == null ||
				insets.isVisible(WindowInsets.Type.statusBars()) || !decor.hasWindowFocus() ||
				app.getGodot() == null ||
				!app.getGodot().isInImmersiveMode() || app.isFinishing() || app.isDestroyed() ||
				app.isInMultiWindowMode() || app.isInPictureInPictureMode() ||
				(app.getWindow().getAttributes().flags & LayoutParams.FLAG_SECURE) != 0) {
			return false;
		}

		int top = insets.getInsets(WindowInsets.Type.displayCutout()).top;
		surface.getLocationOnScreen(position);
		Rect frame = surface.getHolder().getSurfaceFrame();
		return top > 0 && top < surface.getHeight() / 8 &&
				surface.isShown() && surface.getHolder().getSurface().isValid() &&
				position[0] == 0 && position[1] == 0 && surface.getWidth() < surface.getHeight() &&
				frame.width() == surface.getWidth() && frame.height() == surface.getHeight() &&
				surface.getWidth() == decor.getWidth() && surface.getHeight() == decor.getHeight() &&
				(panel == null || (region.width() == frame.width() && region.height() == top));
	}

	@Override
	public void onGlobalFocusChanged(View oldFocus, View newFocus) {
		// GodotEditText requests focus before showSoftInput(). Start the first
		// surface copy here, before the IME window begins its translation.
		boolean leaving = editor != null;
		if (editor != null) {
			editor.removeTextChangedListener(reopen);
			editor = null;
		}
		if (newFocus instanceof GodotEditText) {
			editor = (GodotEditText)newFocus;
			editor.addTextChangedListener(reopen);
			if (panel == null) {
				update(true);
			}
		} else if (preparing) {
			hide();
		} else if (leaving && panel != null && !moving) {
			// A menu can take focus just before Android announces dismissal.
			// If the keyboard stays open, settle back to the clipped header.
			begin(false);
		}
	}

	@Override
	public void onGlobalLayout() {
		update(false);
	}

	private void update(boolean focusRequest) {
		if (!fullscreen()) {
			hide();
			return;
		}
		WindowInsets insets = decor.getRootWindowInsets();
		int keyboard = insets.getInsets(WindowInsets.Type.ime()).bottom;
		boolean showing = insets.isVisible(WindowInsets.Type.ime()) && keyboard > 0;
		if (preparing) {
			if (!showing) {
				return;
			}
			preparing = false;
			if (keyboard + region.height() <= sweep.height() && sweep.height() < surface.getHeight() - keyboard) {
				scheduleSettle();
				return;
			}
			hide();
		}
		if (panel != null) {
			if (closing == showing) {
				begin(!showing);
			}
			return;
		}
		if (!focusRequest && (!showing || !(app.getCurrentFocus() instanceof GodotEditText))) {
			return;
		}
		InputMethodManager manager = app.getSystemService(InputMethodManager.class);
		InputMethodInfo input = manager == null ? null : manager.getCurrentInputMethodInfo();
		if (input == null || !"com.google.android.inputmethod.latin".equals(input.getPackageName()) ||
				manager.isFullscreenMode()) {
			return;
		}

		int top = decor.getRootWindowInsets().getInsets(WindowInsets.Type.displayCutout()).top;
		region.set(0, 0, surface.getWidth(), top);
		if (showing && keyboard + top >= surface.getHeight() - keyboard) {
			return;
		}
		// The final IME inset isn't available at focus time. Cover the upper
		// half at most, then check the actual bounds at the next layout.
		sweep.set(0, 0, region.width(), showing ? keyboard + top : surface.getHeight() / 2);
		standby.set(0, 0, region.width(), Math.min(sweep.height(), 3 * top));
		LayoutParams params = new LayoutParams(region.width(), sweep.height(), LayoutParams.TYPE_APPLICATION_PANEL,
				LayoutParams.FLAG_LAYOUT_IN_SCREEN | LayoutParams.FLAG_NOT_FOCUSABLE | LayoutParams.FLAG_NOT_TOUCHABLE,
				PixelFormat.TRANSLUCENT);
		params.token = decor.getWindowToken();
		params.gravity = Gravity.TOP | Gravity.START;
		params.layoutInDisplayCutoutMode = LayoutParams.LAYOUT_IN_DISPLAY_CUTOUT_MODE_ALWAYS;
		params.setFitInsetsTypes(0);
		params.setTitle("Godot IME header");
		ImageView view = new ImageView(app);
		view.setImportantForAccessibility(View.IMPORTANT_FOR_ACCESSIBILITY_NO);
		view.setScaleType(ImageView.ScaleType.MATRIX);
		try {
			app.getWindowManager().addView(view, params);
		} catch (WindowManager.BadTokenException | WindowManager.InvalidDisplayException e) {
			return;
		}
		panel = view;
		preparing = !showing;
		next = Bitmap.createBitmap(standby.width(), standby.height(), Bitmap.Config.ARGB_8888);
		displayed = Bitmap.createBitmap(standby.width(), standby.height(), Bitmap.Config.ARGB_8888);
		transition = new Bitmap[] {
			Bitmap.createBitmap(sweep.width(), sweep.height(), Bitmap.Config.ARGB_8888),
			Bitmap.createBitmap(sweep.width(), sweep.height(), Bitmap.Config.ARGB_8888)
		};
		begin(false);
	}

	private void begin(boolean hiding) {
		decor.removeCallbacks(refresh);
		// Reveal the leading edge immediately. The first moving copy may
		// finish after the keyboard has already advanced by one frame.
		panel.setClipBounds(null);
		generation++;
		closing = hiding;
		moving = true;
		scheduleSettle();
		copy();
	}

	private void scheduleSettle() {
		decor.removeCallbacks(settle);
		decor.postDelayed(settle, preparing ? 300 : Math.max(60, (long)(405 * android.animation.ValueAnimator.getDurationScale())));
	}

	private void settle() {
		if (closing || preparing) {
			hide();
			return;
		}
		generation++;
		moving = false;
		decor.removeCallbacks(refresh);
		copy();
	}

	// Only one outstanding copy. Checking the panel identity discards late
	// callbacks from an earlier keyboard session, including during relaunch.
	private void copy() {
		if (panel == null || !fullscreen()) {
			hide();
			return;
		}
		ImageView target = panel;
		if (copying) {
			return;
		}
		copying = true;
		int current = generation;
		Bitmap bitmap = moving ? transition[backBuffer] : next;
		try {
			PixelCopy.request(surface, moving ? sweep : standby, bitmap, result -> {
				if (panel != target) {
					return;
				}
				copying = false;
				if (current != generation) {
					copy();
					return;
				}
				if (result != PixelCopy.SUCCESS || !fullscreen()) {
					hide();
					return;
				}
				if (moving) {
					target.setImageBitmap(bitmap);
					backBuffer ^= 1;
					decor.postOnAnimation(refresh);
					return;
				}
				Bitmap previous = displayed;
				displayed = next;
				next = previous;
				target.setClipBounds(region);
				target.setImageBitmap(displayed);
				decor.postDelayed(refresh, 100);
			}, decor.getHandler());
		} catch (IllegalArgumentException e) {
			// The surface can be destroyed between the validity check and the copy.
			hide();
		}
	}

	@Override
	public void onWindowFocusChanged(boolean hasFocus) {
		if (hasFocus) {
			onGlobalLayout();
		} else {
			hide();
		}
	}

	private void hide() {
		preparing = false;
		copying = false;
		if (panel != null) {
			decor.removeCallbacks(settle);
			decor.removeCallbacks(refresh);
			ImageView old = panel;
			panel = null;
			app.getWindowManager().removeViewImmediate(old);
			next = null;
			displayed = null;
			transition = null;
		}
	}

	void detach() {
		if (editor != null) {
			editor.removeTextChangedListener(reopen);
			editor = null;
		}
		ViewTreeObserver observer = decor.getViewTreeObserver();
		if (observer.isAlive()) {
			observer.removeOnGlobalLayoutListener(this);
			observer.removeOnWindowFocusChangeListener(this);
			observer.removeOnGlobalFocusChangeListener(this);
		}
		hide();
	}
}
