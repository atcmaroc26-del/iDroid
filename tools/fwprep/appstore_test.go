// SPDX-License-Identifier: GPL-3.0-or-later

package main

import (
	"os"
	"path/filepath"
	"testing"

	"github.com/blacktop/go-plist"
)

// The Store's browsing jobs stay registered for XPC to start on demand. An already-prepared
// root loses both their old cache removal and their disabled.plist overrides (#804), without
// bringing back Apple ID sign-in, FairPlay DRM, or eager startup at boot.
func TestAppStoreDaemonsStayOnDemand(t *testing.T) {
	storeLabels := []string{
		"com.apple.amsaccountsd",
		"com.apple.appstored",
		"com.apple.itunesstored",
		"com.apple.jetpackassetd",
	}
	stillDisabled := []string{
		"com.apple.appleaccountd",
		"com.apple.fairplayd.H2",
		"com.apple.bookassetd",
	}
	for _, tc := range []struct {
		name    string
		upgrade bool
	}{{"fresh", false}, {"upgrade", true}} {
		t.Run(tc.name, func(t *testing.T) {
			root := t.TempDir()
			xpc := filepath.Join(root, "System/Library/xpc")
			db := filepath.Join(root, "private/var/db/com.apple.xpc.launchd")
			for _, dir := range []string{xpc, db} {
				if err := os.MkdirAll(dir, 0o755); err != nil {
					t.Fatal(err)
				}
			}
			jobs := map[string]any{}
			oldDisabled := map[string]any{}
			for _, label := range append(append([]string{}, storeLabels...), stillDisabled...) {
				jobs["/System/Library/LaunchDaemons/"+label+".plist"] = map[string]any{
					"Label":            label,
					"ProgramArguments": []any{"/usr/libexec/" + label},
					"MachServices":     map[string]any{"test." + label: true},
					"RunAtLoad":        true,
					"KeepAlive":        true,
					"LaunchEvents":     map[string]any{"test.event": true},
				}
				oldDisabled[label] = true
			}
			cache := filepath.Join(xpc, "launchd.plist")
			if tc.upgrade {
				// What v10 left: the original cache beside an empty pruned one, its stamp,
				// and persistent overrides that would otherwise keep the restored jobs off.
				if err := writePlist(cache+".orig", map[string]any{"LaunchDaemons": jobs}); err != nil {
					t.Fatal(err)
				}
				if err := writePlist(cache, map[string]any{"LaunchDaemons": map[string]any{}}); err != nil {
					t.Fatal(err)
				}
				if err := os.WriteFile(filepath.Join(xpc, ".launchd.pruned"), []byte("p1-2-v10\n"), 0o644); err != nil {
					t.Fatal(err)
				}
				if err := writePlist(filepath.Join(db, "disabled.plist"), oldDisabled); err != nil {
					t.Fatal(err)
				}
			} else if err := writePlist(cache, map[string]any{"LaunchDaemons": jobs}); err != nil {
				t.Fatal(err)
			}

			if err := jobCmd([]string{"-root", root}); err != nil {
				t.Fatal(err)
			}
			raw, err := os.ReadFile(cache)
			if err != nil {
				t.Fatal(err)
			}
			var doc map[string]any
			if _, err := plist.Unmarshal(raw, &doc); err != nil {
				t.Fatal(err)
			}
			cached := doc["LaunchDaemons"].(map[string]any)
			raw, err = os.ReadFile(filepath.Join(db, "disabled.plist"))
			if err != nil {
				t.Fatal(err)
			}
			var disabled map[string]any
			if _, err := plist.Unmarshal(raw, &disabled); err != nil {
				t.Fatal(err)
			}

			for _, label := range storeLabels {
				key := "/System/Library/LaunchDaemons/" + label + ".plist"
				job, ok := cached[key].(map[string]any)
				if !ok {
					t.Errorf("%s missing from the launchd cache", label)
					continue
				}
				for _, eager := range []string{"RunAtLoad", "KeepAlive", "LaunchEvents"} {
					if _, present := job[eager]; present {
						t.Errorf("%s kept eager %s", label, eager)
					}
				}
				services, ok := job["MachServices"].(map[string]any)
				if !ok || services["test."+label] != true {
					t.Errorf("%s lost its on-demand MachServices: %#v", label, job["MachServices"])
				}
				if _, off := disabled[label]; off {
					t.Errorf("%s is still disabled on the root", label)
				}
			}
			for _, label := range stillDisabled {
				if _, present := cached["/System/Library/LaunchDaemons/"+label+".plist"]; present {
					t.Errorf("%s was restored beyond App Store browsing", label)
				}
				if off, _ := disabled[label].(bool); !off {
					t.Errorf("%s is no longer disabled", label)
				}
			}
			stamp, err := os.ReadFile(filepath.Join(xpc, ".launchd.pruned"))
			if err != nil || string(stamp) != launchdPruneVersion {
				t.Errorf("prune stamp = %q, %v; want %q", stamp, err, launchdPruneVersion)
			}
		})
	}
}
