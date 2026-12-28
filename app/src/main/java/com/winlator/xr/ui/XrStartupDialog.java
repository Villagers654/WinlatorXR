/*
 * Copyright (C) 2024-2026 WinlatorXR
 *
 * This file is part of WinlatorXR.
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program.  If not, see <http://www.gnu.org/licenses/>.
 */
package com.winlator.xr.ui;

import android.app.Activity;
import android.view.WindowManager;
import android.widget.TextView;

import com.winlator.cmod.EmbeddedRuntime;
import com.winlator.cmod.R;

/** One non-interactive status view for the Android window and the headset. */
public final class XrStartupDialog extends XrContentDialog {
    private final TextView label;
    private final String closingText;
    private volatile boolean closing;

    public XrStartupDialog(Activity activity) {
        super(activity, android.R.style.Theme_Translucent_NoTitleBar_Fullscreen);
        setCancelable(false);
        setContentView(R.layout.xr_startup_dialog);
        contentView = findViewById(R.id.XRStatusPanel);
        label = findViewById(R.id.XRStatusLabel);
        String startingText = activity.getIntent().getStringExtra(EmbeddedRuntime.STARTING_TEXT);
        closingText = activity.getIntent().getStringExtra(EmbeddedRuntime.CLOSING_TEXT);
        label.setText(startingText != null ? startingText : activity.getString(R.string.starting_up));

        // Keep the session focused so controllers work while Windows starts.
        getWindow().addFlags(WindowManager.LayoutParams.FLAG_NOT_FOCUSABLE);
    }

    public boolean isStarting() {
        return !closing;
    }

    public void showClosing() {
        closing = true;
        label.setText(closingText != null ? closingText : getContext().getString(R.string.closing_app));
        if (!isShowing()) show();
    }

    public void onGameWindowReady() {
        if (!closing && isShowing()) dismiss();
    }

    @Override
    public float getXrScale() {
        return 0.8f;
    }
}
