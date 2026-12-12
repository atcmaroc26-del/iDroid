// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

import android.content.Context;
import android.content.res.ColorStateList;
import android.graphics.Color;
import android.graphics.drawable.GradientDrawable;
import android.graphics.drawable.RippleDrawable;
import android.os.Build;
import android.view.Gravity;
import android.view.HapticFeedbackConstants;
import android.view.View;
import android.view.WindowInsets;
import android.widget.LinearLayout;
import android.widget.TextView;

/**
 * Optional iPhone navigation controls above Android's bottom gesture zone. The last action is
 * deliberately Android's Home, a reliable way out when the host's own gesture is unavailable.
 */
final class GuestNavigationBar extends LinearLayout {
    static final String PREFS = "panel", KEY = "guest-navigation";

    interface Listener {
        void onGuestBack();
        void onGuestHome();
        void onGuestRecents();
        void onAndroidHome();
    }

    static boolean enabled(Context context) {
        return context.getSharedPreferences(PREFS, Context.MODE_PRIVATE).getBoolean(KEY, false);
    }

    GuestNavigationBar(Context context, Listener listener) {
        super(context);
        setOrientation(HORIZONTAL);
        setGravity(Gravity.CENTER);
        setBackgroundColor(0xF2141418);
        setElevation(dp(8));
        action("‹", R.string.guest_nav_back, 34, listener::onGuestBack);
        action("○", R.string.guest_nav_home, 25, listener::onGuestHome);
        action("▢", R.string.guest_nav_recents, 25, listener::onGuestRecents);
        action(context.getString(R.string.guest_nav_android), R.string.guest_nav_android_detail,
                14, listener::onAndroidHome);
        setOnApplyWindowInsetsListener((v, insets) -> {
            int reserved = dp(20);
            if (Build.VERSION.SDK_INT >= 30) {
                // Ignoring visibility is intentional: a transient system-bar peek must not
                // resize the SurfaceView and reallocate the GPU display buffers.
                reserved = Math.max(reserved,
                        insets.getInsetsIgnoringVisibility(WindowInsets.Type.navigationBars()).bottom);
            } else {
                reserved = Math.max(reserved, insets.getStableInsetBottom());
            }
            setPadding(dp(8), dp(4), dp(8), reserved);
            return insets;
        });
    }

    private void action(String glyph, int description, int textSize, Runnable run) {
        TextView button = new TextView(getContext());
        button.setText(glyph);
        button.setTextSize(textSize);
        button.setTextColor(0xFFF5F5F7);
        button.setGravity(Gravity.CENTER);
        button.setContentDescription(getContext().getText(description));
        button.setFocusable(true);
        button.setClickable(true);
        button.setMinimumHeight(dp(52));
        button.setTooltipText(getContext().getText(description));
        GradientDrawable mask = new GradientDrawable();
        mask.setColor(Color.WHITE);
        mask.setCornerRadius(dp(14));
        button.setBackground(new RippleDrawable(ColorStateList.valueOf(0x33FFFFFF), null, mask));
        button.setOnClickListener(v -> {
            v.performHapticFeedback(HapticFeedbackConstants.KEYBOARD_TAP);
            run.run();
        });
        addView(button, new LinearLayout.LayoutParams(0, dp(52), 1));
    }

    private int dp(int value) {
        return Math.round(value * getResources().getDisplayMetrics().density);
    }
}
