// SPDX-License-Identifier: GPL-3.0-or-later

package main

import (
	"os"
	"path/filepath"
	"reflect"
	"testing"

	"github.com/blacktop/go-plist"
)

func TestSyncPackageJobsPrunesLegacySyntheticEntries(t *testing.T) {
	root := t.TempDir()
	xpc := filepath.Join(root, "System/Library/xpc")
	if err := os.MkdirAll(xpc, 0o755); err != nil {
		t.Fatal(err)
	}
	cache := filepath.Join(xpc, "launchd.plist")
	const lsdKey = "/System/Library/LaunchDaemons/com.apple.lsd.plist"
	firmware := map[string]any{"Label": "com.apple.lsd", "Program": "/usr/libexec/lsd"}
	legacyASCII := packageJobKey + "wiki.qaq.irisind.plist"
	legacyUTF16 := packageJobKey + "café.plist"
	if err := writePlist(cache, map[string]any{"LaunchDaemons": map[string]any{
		lsdKey:      firmware,
		legacyASCII: map[string]any{"Label": "wiki.qaq.irisind", "Program": "/var/jb/usr/libexec/irisind"},
		legacyUTF16: map[string]any{"Label": "org.example.cafe", "Program": "/var/jb/usr/libexec/cafed"},
	}}); err != nil {
		t.Fatal(err)
	}

	if err := syncPackageJobs(root, true); err != nil {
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
	lds := doc["LaunchDaemons"].(map[string]any)
	if len(lds) != 1 || !reflect.DeepEqual(lds[lsdKey], firmware) {
		t.Fatalf("expected only firmware job after pruning legacy entries, got %#v", lds)
	}

	// Clean cache is not rewritten.
	st, _ := os.Stat(cache)
	if err := os.Chtimes(cache, st.ModTime().Add(-3600e9), st.ModTime().Add(-3600e9)); err != nil {
		t.Fatal(err)
	}
	before, _ := os.Stat(cache)
	if err := syncPackageJobs(root, true); err != nil {
		t.Fatal(err)
	}
	if after, _ := os.Stat(cache); !after.ModTime().Equal(before.ModTime()) {
		t.Error("clean launchd.plist was rewritten")
	}
}

func TestSyncTweakDaemonsRemovesLegacyList(t *testing.T) {
	root := t.TempDir()
	list := filepath.Join(root, tweakDaemonsPath)
	if err := os.MkdirAll(filepath.Dir(list), 0o755); err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(list, []byte("mediaserverd\n"), 0o644); err != nil {
		t.Fatal(err)
	}
	if err := syncTweakDaemons(root, true); err != nil {
		t.Fatal(err)
	}
	if _, err := os.Stat(list); !os.IsNotExist(err) {
		t.Fatalf("expected legacy tweak-daemons list removed, got %v", err)
	}
	// Idempotent when already absent.
	if err := syncTweakDaemons(root, false); err != nil {
		t.Fatal(err)
	}
}

// A host's jobs live beside system jobs: syncing legacy package cleanup leaves host jobs alone,
// host jobs cannot hijack a system label, and removing a host plist removes its cache entry.
func TestSyncHostJobs(t *testing.T) {
	root := t.TempDir()
	xpc := filepath.Join(root, "System/Library/xpc")
	host := filepath.Join(root, "private/var/idroid/LaunchDaemons")
	for _, d := range []string{xpc, host} {
		if err := os.MkdirAll(d, 0o755); err != nil {
			t.Fatal(err)
		}
	}
	cache := filepath.Join(xpc, "launchd.plist")
	const lsdKey = "/System/Library/LaunchDaemons/com.apple.lsd.plist"
	firmware := map[string]any{"Label": "com.apple.lsd", "Program": "/usr/libexec/lsd"}
	if err := writePlist(cache, map[string]any{"LaunchDaemons": map[string]any{
		lsdKey:                      firmware,
		packageJobKey + "old.plist": map[string]any{"Label": "org.example.old", "Program": "/var/jb/usr/libexec/old"},
	}}); err != nil {
		t.Fatal(err)
	}
	helper := map[string]any{"Label": "com.x86sim.openurl", "ProgramArguments": []any{"/usr/libexec/x86sim/openurl"},
		"RunAtLoad": true, "KeepAlive": true}
	if err := writePlist(filepath.Join(host, "job.plist"), helper); err != nil {
		t.Fatal(err)
	}
	agent := map[string]any{"Label": "com.x86sim.agent", "Program": "/usr/libexec/x86sim/agent", "LimitLoadToSessionType": "Aqua"}
	if err := writePlist(filepath.Join(host, "agent.plist"), agent); err != nil {
		t.Fatal(err)
	}
	if err := writePlist(filepath.Join(host, "thief.plist"), map[string]any{"Label": "com.apple.lsd", "Program": "/usr/libexec/x86sim/fake"}); err != nil {
		t.Fatal(err)
	}
	read := func() map[string]any {
		t.Helper()
		var doc map[string]any
		raw, err := os.ReadFile(cache)
		if err == nil {
			_, err = plist.Unmarshal(raw, &doc)
		}
		if err != nil {
			t.Fatal(err)
		}
		return doc["LaunchDaemons"].(map[string]any)
	}
	if err := hostJobSource.sync(root, true); err != nil {
		t.Fatal(err)
	}
	if err := syncPackageJobs(root, true); err != nil {
		t.Fatal(err)
	}
	lds := read()
	if len(lds) != 3 || !reflect.DeepEqual(lds["/System/Library/LaunchDaemons/dev.idroid.host.job.plist"], helper) ||
		!reflect.DeepEqual(lds["/System/Library/LaunchAgents/dev.idroid.host.agent.plist"], agent) || !reflect.DeepEqual(lds[lsdKey], firmware) {
		t.Errorf("jobs = %#v", lds)
	}
	// An agent's file is there too: a login looks for agents in the folder.
	agentFile := filepath.Join(root, "System/Library/LaunchAgents/dev.idroid.host.agent.plist")
	if _, err := os.Stat(agentFile); err != nil {
		t.Error(err)
	}
	// The host's jobs gone from their folder: they go, firmware stays.
	for _, name := range []string{"job.plist", "agent.plist"} {
		if err := os.Remove(filepath.Join(host, name)); err != nil {
			t.Fatal(err)
		}
	}
	if err := hostJobSource.sync(root, true); err != nil {
		t.Fatal(err)
	}
	if lds = read(); len(lds) != 1 || !reflect.DeepEqual(lds[lsdKey], firmware) {
		t.Errorf("after the host's job went: %#v", lds)
	}
	if _, err := os.Stat(agentFile); !os.IsNotExist(err) {
		t.Errorf("the agent's file after its job went: %v", err)
	}
}

func TestOwnJobsUnifiedDaemonReplacesLegacyDaemons(t *testing.T) {
	root := t.TempDir()
	libexec := filepath.Join(root, "usr/libexec")
	if err := os.MkdirAll(libexec, 0o755); err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(filepath.Join(libexec, "idroid-daemon"), nil, 0o755); err != nil {
		t.Fatal(err)
	}
	lds := map[string]any{
		mdnsJobKey: map[string]any{
			"Label":        "com.apple.mDNSResponder",
			"MachServices": map[string]any{"com.apple.dnssd.service": true},
		},
		installerJobKey: installerJob(),
		dnsJobKey:       map[string]any{"Label": "dev.idroid.dns"},
		locationJobKey:  locationJob(),
		cellularJobKey:  cellularJob(),
	}
	if !ownJobs(root, lds) {
		t.Fatal("expected ownJobs to report change when switching to idroid-daemon")
	}
	if lds[daemonJobKey] == nil {
		t.Fatal("missing dev.idroid.daemon job")
	}
	for _, legacy := range []string{installerJobKey, dnsJobKey, locationJobKey, cellularJobKey} {
		if lds[legacy] != nil {
			t.Errorf("legacy job %s was not removed", legacy)
		}
	}
	mdnsServices := lds[mdnsJobKey].(map[string]any)["MachServices"].(map[string]any)
	if mdnsServices["com.apple.dnssd.service"] != nil {
		t.Error("mDNSResponder still owns com.apple.dnssd.service")
	}
	daemonServices := lds[daemonJobKey].(map[string]any)["MachServices"].(map[string]any)
	if daemonServices["com.apple.dnssd.service"] != true {
		t.Error("dev.idroid.daemon does not own com.apple.dnssd.service")
	}
	if ownJobs(root, lds) {
		t.Error("second ownJobs call should be a no-op")
	}
}
