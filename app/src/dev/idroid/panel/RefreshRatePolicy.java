// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

/** Pure refresh-rate selection shared by boot pacing and host-JVM tests. */
final class RefreshRatePolicy {
    static final String PREFS = "panel", KEY = "refresh-cap";
    static final int AUTO = 0;

    private RefreshRatePolicy() { }

    static int sanitize(int cap) {
        return cap == 60 || cap == 120 ? cap : AUTO;
    }

    /**
     * Highest same-resolution mode allowed by both Android's per-user peak and the user's
     * optional cap. A guest's beat is fixed at boot, so boot passes saver=false; saver only
     * caps the window/layer requests dynamically while it is enabled.
     */
    static float choose(float active, float systemPeak, float[] sameResolutionModes, int requestedCap,
                        boolean saver) {
        float cap = sanitize(requestedCap);
        if (systemPeak > 0) cap = cap == 0 ? systemPeak : Math.min(cap, systemPeak);
        if (saver) cap = cap == 0 ? 60 : Math.min(cap, 60);
        float allowed = 0;
        if (sameResolutionModes != null) {
            for (float rate : sameResolutionModes) {
                if (rate > 0 && (cap == 0 || rate <= cap + 1)) allowed = Math.max(allowed, rate);
            }
        }
        if (allowed == 0) allowed = cap == 0 ? active : Math.min(active, cap);
        return allowed;
    }
}
