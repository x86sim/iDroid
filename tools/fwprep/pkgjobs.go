// SPDX-License-Identifier: GPL-3.0-or-later

package main

// Legacy package launchd cache cleanup and host-supplied LaunchDaemons.
//
// Earlier builds copied /var/jb/Library/LaunchDaemons/*.plist statically into
// /System/Library/xpc/launchd.plist under synthetic /System/Library/LaunchDaemons/dev.idroid.package.*
// keys and maintained a static tweak-daemons list. That caused package upgrades and
// `launchctl bootout` calls targeting real plist paths to miss the synthetic cache keys.
//
// Package LaunchDaemons are now loaded dynamically at runtime by idroid-daemon under
// each plist's real path (matching vphone-cli's vphoned), and tweak loading is owned by
// launchdhook-idroid.dylib + SystemHook-idroid.dylib. syncPackageJobs / syncTweakDaemons
// now only clean up stale synthetic entries left in launchd.plist or tweak-daemons by
// earlier versions.
//
// A host app's own daemons (x86Sim's guest helpers) still come from
// /private/var/idroid/LaunchDaemons, which the host fills before the boot: `fwprep job`
// registers what is there every time via hostJobSource, and takes out what is no longer
// there.

import (
	"bytes"
	"fmt"
	"os"
	"path/filepath"
	"reflect"
	"sort"
	"strings"

	"github.com/blacktop/go-plist"
)

const (
	packageJobKey    = "/System/Library/LaunchDaemons/dev.idroid.package."
	tweakDaemonsPath = "System/Library/Caches/idroid/tweak-daemons"
	// More than a job is: a file of another kind is not read into memory.
	hostJobMaxSize = 1 << 20
)

func isPackageJobKey(key string) bool {
	return strings.HasPrefix(key, packageJobKey)
}

// Where host-supplied jobs come from: their folder in the root, what the name in their keys
// in launchd's cache starts with (a key under /System/Library/LaunchDaemons that no file of
// the firmware has: launchd starts only those), and what the log calls one.
type jobSource struct{ dir, key, what string }

var hostJobSource = jobSource{
	"private/var/idroid/LaunchDaemons",
	"dev.idroid.host.",
	"host job",
}

// cacheKey is a job's key in launchd's cache. One that names a session type is an agent of
// the user's session (macOS).
func (src jobSource) cacheKey(name string, job map[string]any) string {
	folder := "LaunchDaemons"
	if job["LimitLoadToSessionType"] != nil {
		folder = "LaunchAgents"
	}
	return "/System/Library/" + folder + "/" + src.key + name
}

func (src jobSource) owns(key string) bool {
	return strings.HasPrefix(filepath.Base(key), src.key)
}

// syncAgentFiles makes the source's files in /System/Library/LaunchAgents the agents of
// jobs: a login reads that folder, and launchd's cache for what it finds there.
func (src jobSource) syncAgentFiles(root string, jobs map[string]any) error {
	const folder = "System/Library/LaunchAgents"
	have, _ := filepath.Glob(filepath.Join(root, folder, src.key+"*.plist"))
	for _, path := range have {
		if jobs["/"+folder+"/"+filepath.Base(path)] == nil {
			if err := os.Remove(path); err != nil {
				return err
			}
		}
	}
	for key, job := range jobs {
		if filepath.Dir(key) != "/"+folder {
			continue
		}
		b, err := plist.Marshal(job, plist.XMLFormat)
		if err != nil {
			return err
		}
		path := filepath.Join(root, key)
		if prev, err := os.ReadFile(path); err == nil && bytes.Equal(prev, b) {
			continue
		}
		if err := os.MkdirAll(filepath.Dir(path), 0o755); err != nil {
			return err
		}
		if err := writeFileAtomicMode(path, b, 0o444); err != nil {
			return err
		}
	}
	return nil
}

// jobs reads the source's jobs, by their key in launchd's cache. A file that is not a job is
// reported and left out.
func (src jobSource) jobs(root string) map[string]map[string]any {
	jobs := map[string]map[string]any{}
	dir := filepath.Join(root, src.dir)
	entries, err := os.ReadDir(dir)
	if err != nil {
		return jobs
	}
	for _, e := range entries {
		name := e.Name()
		if !strings.HasSuffix(name, ".plist") {
			continue
		}
		job, err := readHostJob(filepath.Join(dir, name))
		if err != nil {
			fmt.Printf("%s %s left out: %v\n", src.what, name, err)
			continue
		}
		jobs[src.cacheKey(name, job)] = job
	}
	return jobs
}

func readHostJob(path string) (map[string]any, error) {
	st, err := os.Lstat(path)
	if err != nil {
		return nil, err
	}
	if !st.Mode().IsRegular() || st.Size() > hostJobMaxSize {
		return nil, fmt.Errorf("not a job's file")
	}
	raw, err := os.ReadFile(path)
	if err != nil {
		return nil, err
	}
	var job map[string]any
	if _, err := plist.Unmarshal(raw, &job); err != nil {
		return nil, fmt.Errorf("not a property list: %w", err)
	}
	label, _ := job["Label"].(string)
	if label == "" {
		return nil, fmt.Errorf("no Label")
	}
	program, _ := job["Program"].(string)
	if args, _ := job["ProgramArguments"].([]any); program == "" && len(args) > 0 {
		program, _ = args[0].(string)
	}
	if !strings.HasPrefix(program, "/") {
		return nil, fmt.Errorf("no program with an absolute path")
	}
	if disabled, _ := job["Disabled"].(bool); disabled {
		return nil, fmt.Errorf("Disabled")
	}
	return job, nil
}

// sync makes the source's jobs in launchd's cache the ones in its folder (enable), or none.
// The cache is written only when that changes it.
func (src jobSource) sync(root string, enable bool) error {
	cachePath := filepath.Join(root, "System/Library/xpc/launchd.plist")
	raw, err := os.ReadFile(cachePath)
	if os.IsNotExist(err) {
		return nil
	}
	if err != nil {
		return fmt.Errorf("read launchd.plist: %w", err)
	}
	// Before every boot, and on most systems there are no such jobs to add or remove: a
	// cache without the keys' prefix has none. A binary property list stores a string as
	// ASCII, or as UTF-16BE when a job's file name has non-ASCII characters.
	var found map[string]map[string]any
	if enable {
		found = src.jobs(root)
	}
	if len(found) == 0 && !bytes.Contains(raw, []byte(src.key)) && !bytes.Contains(raw, utf16BE(src.key)) {
		return src.syncAgentFiles(root, nil)
	}
	var doc map[string]any
	if _, err := plist.Unmarshal(raw, &doc); err != nil {
		return fmt.Errorf("unmarshal launchd.plist: %w", err)
	}
	lds, ok := doc["LaunchDaemons"].(map[string]any)
	if !ok {
		return fmt.Errorf("launchd.plist has no LaunchDaemons")
	}

	have := map[string]any{}
	labels, services := map[string]string{}, map[string]string{}
	for key, rawJob := range lds {
		if src.owns(key) {
			have[key] = rawJob
			continue
		}
		job, _ := rawJob.(map[string]any)
		label, _ := job["Label"].(string)
		labels[label] = label
		for service := range machServices(job) {
			services[service] = label
		}
	}

	want := map[string]any{}
	if len(found) > 0 {
		keys := make([]string, 0, len(found))
		for key := range found {
			keys = append(keys, key)
		}
		sort.Strings(keys)
		for _, key := range keys {
			job := found[key]
			label := job["Label"].(string)
			file := strings.TrimPrefix(filepath.Base(key), src.key)
			if owner, taken := labels[label]; taken {
				fmt.Printf("%s %s left out: the label %s is %s's\n", src.what, file, label, ownerOf(owner, label))
				continue
			}
			conflict := ""
			for service := range machServices(job) {
				if owner, taken := services[service]; taken {
					conflict = fmt.Sprintf("the Mach service %s is %s's", service, owner)
					break
				}
			}
			if conflict != "" {
				fmt.Printf("%s %s left out: %s\n", src.what, file, conflict)
				continue
			}
			labels[label] = file
			for service := range machServices(job) {
				services[service] = label
			}
			want[key] = job
			fmt.Printf("%s %s: %s\n", src.what, file, label)
		}
	}

	if err := src.syncAgentFiles(root, want); err != nil {
		return err
	}
	if reflect.DeepEqual(have, want) {
		return nil
	}
	for key := range have {
		delete(lds, key)
	}
	for key, job := range want {
		lds[key] = job
	}
	out, err := plist.Marshal(doc, plist.BinaryFormat)
	if err != nil {
		return fmt.Errorf("marshal launchd.plist: %w", err)
	}
	return writeLaunchdCache(cachePath, out)
}

// syncPackageJobs removes any legacy synthetic dev.idroid.package.* entries from
// /System/Library/xpc/launchd.plist. Package daemons are loaded dynamically by
// idroid-daemon under their real paths instead of statically cached here.
func syncPackageJobs(root string, _ bool) error {
	cachePath := filepath.Join(root, "System/Library/xpc/launchd.plist")
	raw, err := os.ReadFile(cachePath)
	if os.IsNotExist(err) {
		return nil
	}
	if err != nil {
		return fmt.Errorf("read launchd.plist: %w", err)
	}
	if !bytes.Contains(raw, []byte(packageJobKey)) && !bytes.Contains(raw, utf16BE(packageJobKey)) {
		return nil
	}
	var doc map[string]any
	if _, err := plist.Unmarshal(raw, &doc); err != nil {
		return fmt.Errorf("unmarshal launchd.plist: %w", err)
	}
	lds, ok := doc["LaunchDaemons"].(map[string]any)
	if !ok {
		return fmt.Errorf("launchd.plist has no LaunchDaemons")
	}
	changed := false
	for key := range lds {
		if isPackageJobKey(key) {
			delete(lds, key)
			changed = true
		}
	}
	if !changed {
		return nil
	}
	out, err := plist.Marshal(doc, plist.BinaryFormat)
	if err != nil {
		return fmt.Errorf("marshal launchd.plist: %w", err)
	}
	return writeLaunchdCache(cachePath, out)
}

func utf16BE(ascii string) []byte {
	out := make([]byte, 0, 2*len(ascii))
	for i := 0; i < len(ascii); i++ {
		out = append(out, 0, ascii[i])
	}
	return out
}

func ownerOf(owner, label string) string {
	if owner == label {
		return "the system"
	}
	return owner
}

func machServices(job map[string]any) map[string]any {
	services, _ := job["MachServices"].(map[string]any)
	return services
}

// syncTweakDaemons removes any legacy static tweak-daemons list now that SystemHook owns
// tweak injection.
func syncTweakDaemons(root string, _ bool) error {
	path := filepath.Join(root, tweakDaemonsPath)
	err := os.Remove(path)
	if os.IsNotExist(err) {
		return nil
	}
	return err
}
