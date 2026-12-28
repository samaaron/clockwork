// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-Clockwork-Commercial
// Copyright (c) 2026 Sam Aaron
/*
 * Clockwork's software bill of materials, one per build target.
 *
 * What a build contains depends on the target: the Rust crates cargo resolves
 * for that triple and the features CMake's options turn on, the npm packages
 * the web client ships, and the vendored C and C++ (src/vendor,
 * src/native/vendor, external, smoothie's JUCE, what CMake fetches) that the
 * target's build options compile in. The crates and packages come from the
 * lockfiles through `cargo metadata` and package-lock.json; the vendored code
 * has no package manager, so docs/components.cdx.json lists it by hand with
 * the targets and CMake options that include each entry, and this script
 * keeps that list true.
 *
 *   node scripts/sbom.mjs check
 *       Fails when vendored code or a FetchContent_Declare (in a CMakeLists.txt
 *       or an external/fetch-*.cmake) has no entry in the
 *       list, when an entry's path is gone, when an entry's version is not
 *       the GIT_TAG the build fetches or not what the vendored source itself
 *       says (clockwork:version_file and clockwork:version_pattern name where
 *       to read it), when an entry names no targets, or when it names a CMake
 *       option that does not exist. An unlisted vendored library makes the
 *       SBOM incomplete. Also fails when an entry marked clockwork:submodule
 *       is not checked out at the commit the entry records.
 *
 *       Code we forked and now maintain as our own goes in the list as an
 *       ancestor (metadata.component.pedigree.ancestors), not as a component.
 *       check checks its path, version and upstream commit like any entry,
 *       target puts it in each document's metadata, and scan skips it.
 *
 *       Vendored code is listed in one of three ways, depending on how much of
 *       it is still upstream's code (measured for each entry on 29 Nov 2026):
 *       - An upstream library with a few of our changes (oscpack, midir,
 *         symphonia-bundle-flac, Ableton Link): the entry keeps upstream's
 *         name, author and version, sets clockwork:modified to yes, and
 *         describes our changes in pedigree.notes or pedigree.patches. scan
 *         looks it up by its upstream commit.
 *       - Our own code with its own licence (Smoothie): set clockwork:own to
 *         yes, and give our name and author but no version; target sets the
 *         version to the document's. scan does not look it up. Third-party code
 *         inside it goes in its `components` (Smoothie's JUCE modules), and
 *         scan looks those up like any other entry.
 *       - Our own code adapted from a third-party file (LinkAudioInputRenderer):
 *         as above, plus the original file in pedigree.ancestors. scan looks it
 *         up by that ancestor's upstream commit.
 *
 *       Code that comes with the compiler and is linked into what it builds
 *       (Emscripten's system libraries: musl, LLVM's runtime libraries and
 *       dlmalloc are nested in that entry) is in no project's tree. Its
 *       entry has clockwork:toolchain in place of a path, and check holds
 *       its version to the file in the tree that pins the toolchain
 *       (clockwork:version_file).
 *
 *   node scripts/sbom.mjs target <name>|all [outdir] [version]
 *       Writes CycloneDX 1.6 JSON for one CI target (linux-x64, linux-arm64,
 *       linux-x86, macos-arm64, macos-x64, windows-x64, web) or all of them,
 *       as <outdir>/clockwork-<target>.cdx.json (outdir defaults to
 *       build/sbom). Each is the default build of that target: CMake's option
 *       defaults, read from CMakeLists.txt, decide the cargo features and
 *       which vendored entries are compiled in. A build with other options is
 *       a different product and gets its own document: `--option NAME=ON|OFF`
 *       (repeatable) overrides a default, and `--variant <label>` names the
 *       document <outdir>/<project>-<target>-<label>.cdx.json, so Debian's
 *       package (-DCLOCKWORK_PLUGINS=OFF) has one beside the default build's.
 *       The pins are written with the same overrides, as one configure builds
 *       them.
 *
 *       `module` is one more target, written only when it is named: the
 *       sandbox module (CMake's CLOCKWORK_SANDBOX_MODULE), which is the web
 *       target's Emscripten build of the engine without the page's npm
 *       packages and without the MIDI and gamepad modules.
 *
 *       The documents are reproducible from a commit: the list, the lockfiles
 *       and this script are all in the tree, so a project that pins clockwork
 *       as a submodule regenerates the document for its pin and references it
 *       from its own SBOM rather than copying its contents.
 *
 *   node scripts/sbom.mjs target <name> [outdir] [version] --build <dir> [--compiled <file>]...
 *       Writes the documents for one existing build. <dir> is the CMake build
 *       directory (for a product, the build of the project it pins). Options
 *       are read from <dir>/CMakeCache.txt instead of using the defaults.
 *       Every file in <dir>/compile_commands.json, and every include directory
 *       it uses, must belong to a project's own code, to a component listed in
 *       the document for this target, or to files the configure generated.
 *       `--compiled` adds another compilation database, for code the product
 *       compiles outside CMake (such as a Rust build script's cc builds). The
 *       run fails, writing nothing, on vendored code with no entry, on a
 *       component the options should have left out but the build compiled,
 *       and on a file outside every project. Include directories outside every
 *       project (the toolchain's and the system's) are allowed and counted.
 *       The run also fails on a build that breaks a VEX statement's
 *       clockwork:compiles_only rule (described under scan), and each
 *       document that lists the rule's component records the rule and the
 *       number of files the build compiled from that component.
 *
 *       For the web and module targets the run also reads the Emscripten
 *       that made the build (the folder of the build's CMAKE_TOOLCHAIN_FILE)
 *       and fails unless it is the version the list's Emscripten entry
 *       records, with the library versions nested in that entry. A module
 *       target's documents each record a hash of the C the build generated.
 *
 *       A native build that links a sandbox module (CLOCKWORK_SANDBOX_DIR in
 *       its CMakeCache.txt) needs that module's documents in
 *       <CLOCKWORK_SANDBOX_DIR>/sbom, where `target module <that folder>
 *       --build <the module's build>` writes them. The run fails if they are
 *       missing, or if they record another hash than the C in the folder
 *       has. It copies them beside the documents it writes for the build, and
 *       clockwork's document lists the module as a component that refers to
 *       them.
 *
 *   node scripts/sbom.mjs target ... --notices
 *       Adds to each component of the documents what a product needs to write
 *       its third-party notices (the MIT, BSD and Apache licences each
 *       require their text and the copyright notice to go with a binary):
 *       - each of the component's licence files, whole, in CycloneDX
 *         `evidence.licenses`, with the licences its text holds;
 *       - the component's own copyright lines, in `evidence.copyright`;
 *       - a package's authors, for a package whose files carry no copyright
 *         line;
 *       - the scope "excluded" on a crate that is not in the program, because
 *         only build scripts or proc-macros use it.
 *       - clockwork:used-by on a crate: the project's own crates that use it.
 *       A crate's files are read from its source folder and an npm package's
 *       from its installed folder, so `npm ci` must have run. A list entry's
 *       are the licence files in its clockwork:path, or the files it names:
 *       clockwork:licence_file (comma-separated paths from the project's
 *       root) for its licence text, and clockwork:notice_file for files read
 *       only for their copyright lines. An entry for code that is not in the
 *       tree (fetched by the build, or part of the toolchain) states its
 *       notice in `copyright`, or names a copy of upstream's file kept in the
 *       tree. Without --notices the documents have none of this.
 *
 *   node scripts/sbom.mjs scan [--unbuilt] <document>...
 *       Looks every component of the documents up in the advisory databases
 *       and fails on any advisory not accepted by docs/vex.cdx.json. Crates
 *       and npm packages are looked up by purl; vendored code by the upstream
 *       commit it was taken from (clockwork:upstream_commit; for a fork, the
 *       commit it forked from), which OSV matches against the git ranges of
 *       CVE records; code with no public repository (the ASIO SDK) by a
 *       keyword search of the NVD (clockwork:advisory_search). A component
 *       with none of these fails the scan: the vendored code is exactly what
 *       a lockfile scanner never sees, so nothing is skipped. For a library
 *       CMake fetches, the recorded commit is also checked against what the
 *       tag points at today. Needs the network.
 *
 *       A statement in docs/vex.cdx.json accepts one advisory for one
 *       component. It must have one or both of these properties, and the
 *       scan fails on an accepted advisory whose statement has neither:
 *       - clockwork:review_by, a date written YYYY-MM-DD. The scan fails
 *         from the day after that date, until the statement has been read
 *         again and given a later date.
 *       - clockwork:compiles_only, for a statement that the vulnerable code
 *         is not compiled in. It lists the files of the component that a
 *         build may compile, comma-separated: each is a path from the root
 *         of the project the statement is in, and * in the file's name
 *         matches any run of characters ("" allows no file). `target
 *         --build` checks the rule against the build. The scan fails on a
 *         document that lists the component and has no record of that
 *         check, which is every document written without --build.
 *
 *       A statement whose advisory the scan did not find is stale and fails
 *       it, with one exception. OSV matches a commit only once it has
 *       indexed it, which can be weeks after the commit was made. So for a
 *       component looked up by commit, the scan reads the advisory's own
 *       record: if OSV lists it as open, with no fix, the statement stays in
 *       use and the report says that the commit may not be indexed yet. An
 *       advisory OSV has not matched to the commit can't be reported, so
 *       until it is indexed the scan can miss a new one for that component.
 *
 *       scan --unbuilt is for documents written without --build, before
 *       there is a build: a release can look its components up first and
 *       stop on a new advisory before it builds anything. It asks for no
 *       record of a clockwork:compiles_only check, and is otherwise the
 *       same scan. The build's own documents are still scanned without it.
 *
 * Every command takes `--root <dir>` to run on another project's list
 * (project() below says what that list states). A project that pins other
 * projects as submodules (clockwork, or a product built on it) gets their
 * documents for each target from the pins, written beside its own, and lists
 * each direct pin as a component referring to its document; the pins' own
 * pins are reached the same way through them. Its scan applies the VEX
 * statements of every project in the chain.
 *
 * A product that is a Rust program and links clockwork's crates itself (Sonic
 * Pi's plugin uses clockwork-sys with CLOCKWORK_RUST off) sets
 * clockwork:cargo-manifest. Its crates then come from its own lockfile and go
 * in its document, and clockwork's document lists no crates. Each path
 * dependency must be one of: a fork in the product's list with
 * clockwork:targets "cargo" (added to each document whose resolve reaches
 * it), code inside a pinned project (that project's document lists it), or
 * the product's own code. Any other path dependency fails the run.
 *
 * Needs node and cargo (for `cargo metadata`); no other tools.
 */
import { execFileSync } from "node:child_process";
import { createHash, randomUUID } from "node:crypto";
import { existsSync, mkdirSync, readFileSync, readdirSync, realpathSync, statSync, writeFileSync } from "node:fs";
import { basename, dirname, join, relative, resolve, sep } from "node:path";
import { fileURLToPath } from "node:url";

const ROOT = join(dirname(fileURLToPath(import.meta.url)), "..");

// Where clockwork's hand-carried code lives. Each entry directly under one of
// these must be covered by a component's `clockwork:path`.
const VENDOR_DIRS = ["src/vendor", "src/native/vendor", "external"];
// A project's own files that sit next to vendored code: CMake glue, notes on what it vendors, READMEs.
const OWN = [/\.cmake$/, /^CLOCKWORK.*\.md$/i, /^README(\.md)?$/i, /^\./];
// Not descended into when looking for CMakeLists.txt.
const SKIP = new Set([".git", "node_modules", "target", "build", "dist"]);

// The CI targets (ci.yml's native matrix, and the web build). `kind` is what
// a vendored entry's clockwork:targets names; windows-x64 is also "windows".
const TARGETS = {
  "linux-x64":   { kind: "native", triple: "x86_64-unknown-linux-gnu" },
  "linux-arm64": { kind: "native", triple: "aarch64-unknown-linux-gnu" },
  "linux-x86":   { kind: "native", triple: "i686-unknown-linux-gnu" },
  "macos-arm64": { kind: "native", triple: "aarch64-apple-darwin" },
  "macos-x64":   { kind: "native", triple: "x86_64-apple-darwin" },
  "windows-x64": { kind: "native", triple: "x86_64-pc-windows-msvc", windows: true },
  // Not built by clockwork's CI. A product that ships it (Sonic Pi's plugin) adds it to its clockwork:targets.
  "windows-arm64": { kind: "native", triple: "aarch64-pc-windows-msvc", windows: true, ci: false },
  // The engine's Rust umbrella compiled into the wasm module, plus the MIDI
  // and gamepad subsystems built as wasm-bindgen modules (build-web-subsystems.sh).
  "web":         { kind: "web", triple: "wasm32-unknown-emscripten", subsystems: "wasm32-unknown-unknown" },
  // The sandbox module (CMake's CLOCKWORK_SANDBOX_MODULE): the Emscripten build of the engine that wasm2c translates
  // to C for a native host. It contains the same code as the web target's module, and neither the page's npm
  // packages nor the MIDI and gamepad modules. Not a CI target: `target module --build` writes its documents from a module's
  // build, and a native build that links that module (CMake's CLOCKWORK_SANDBOX_DIR) refers to them.
  "module":      { kind: "web", triple: "wasm32-unknown-emscripten", npm: false, ci: false, options: { CLOCKWORK_SANDBOX_MODULE: true } },
};
// The targets `target all` writes when a project's list doesn't set clockwork:targets.
const CI_TARGETS = Object.keys(TARGETS).filter((t) => TARGETS[t].ci !== false);

const prop = (c, name) => c.properties?.find((p) => p.name === `clockwork:${name}`)?.value;
// Returns a component followed by every component nested in it (CycloneDX `components`), e.g. Smoothie and its JUCE
// modules.
const withInner = (c) => [c, ...(c.components ?? []).flatMap(withInner)];
// True for an entry with clockwork:own = yes: our own code (Smoothie, LinkAudioInputRenderer). Such an entry has no
// version in the list; targetDocument() sets it to the document's version.
const isOwn = (c) => prop(c, "own") === "yes";

// A project: the tree whose docs/components.cdx.json is read. clockwork by
// default; `--root <dir>` names another tree, which states in its list's
// metadata properties (each comma-separated where it is a list):
//   clockwork:vendor-dirs    where its vendored code lives ("" for nowhere)
//   clockwork:option-prefix  the prefix of its CMake options
//   clockwork:skip-dirs      directories not searched for CMakeLists.txt
//   clockwork:pins           submodules that are projects with lists of their
//                            own (clockwork, or a product built on it); they
//                            describe themselves, so their trees are skipped
//                            here too
//   clockwork:targets        the targets it ships; `target all` writes these
//                            for it and its pins (clockwork's CI targets if
//                            unset)
//   clockwork:cargo-manifest for a product that is a Rust program: its
//                            Cargo.toml, whose lockfile gives the crates in
//                            its binary
//   clockwork:npm            directories whose package.json and
//                            package-lock.json list the npm packages it
//                            ships, on every target (unset: the root's, on
//                            the web target only)
//   clockwork:own-dirs       directories outside its root that hold its own
//                            code, for the --build check
export function project(root = ROOT) {
  const list = JSON.parse(readFileSync(join(root, "docs", "components.cdx.json"), "utf8"));
  const setting = (name) => prop(list.metadata ?? {}, name);
  const csv = (v) => (v === undefined ? null : v.split(",").map((s) => s.trim()).filter(Boolean));
  const pins = csv(setting("pins")) ?? [];
  const name = list.metadata?.component?.name ?? "clockwork";
  const targets = csv(setting("targets")) ?? CI_TARGETS;
  for (const t of targets) {
    if (!TARGETS[t]) throw new Error(`${name}: clockwork:targets names ${t}; one of ${Object.keys(TARGETS).join(", ")}`);
  }
  return {
    root,
    list,
    name,
    vendorDirs: csv(setting("vendor-dirs")) ?? VENDOR_DIRS,
    optionPrefix: setting("option-prefix") ?? "CLOCKWORK_",
    skipDirs: new Set([...(csv(setting("skip-dirs")) ?? []), ...pins]),
    pins,
    targets,
    // true when clockwork's own Rust umbrella exists, which a default build links
    cargo: existsSync(join(root, "rust", "clockwork-native", "Cargo.toml")),
    cargoManifest: setting("cargo-manifest") ?? null,
    npmDirs: csv(setting("npm")),
    ownDirs: csv(setting("own-dirs")) ?? [],
  };
}

// Every project a project pins, directly or through its pins, once each.
function pinnedProjects(proj, out = new Map()) {
  for (const path of proj.pins) {
    const pin = project(join(proj.root, path));
    const key = realpathSync(pin.root);
    if (out.has(key)) continue;
    out.set(key, pin);
    pinnedProjects(pin, out);
  }
  return [...out.values()];
}

// True when path p is dir or inside it. Both must be canonical (see canonical()).
const within = (p, dir) => p === dir || p.startsWith(dir.endsWith(sep) ? dir : dir + sep);

// Resolves symlinks (macOS's /tmp is /private/tmp) and, on Windows, the on-disk case of each name. If the path doesn't
// exist (a build output since removed), the existing part is resolved and the rest appended unchanged.
function canonical(p) {
  let head = resolve(p);
  const tail = [];
  while (!existsSync(head)) {
    const up = dirname(head);
    if (up === head) break;
    tail.unshift(basename(head));
    head = up;
  }
  return join(realpathSync.native(head), ...tail);
}

// The commit `dir` is checked out at if it is the top of a git checkout (a submodule), otherwise null.
function checkedOut(dir) {
  const git = (...args) => execFileSync("git", ["-C", dir, ...args], { encoding: "utf8", stdio: ["ignore", "pipe", "ignore"] }).trim();
  try {
    if (canonical(git("rev-parse", "--show-toplevel")) !== canonical(dir)) return null;
    return git("rev-parse", "HEAD");
  } catch {
    return null;
  }
}

function cmakeFiles(proj, dir = proj.root, out = []) {
  for (const name of readdirSync(dir)) {
    if (SKIP.has(name) || name.startsWith("build")) continue;
    const p = join(dir, name);
    if (proj.skipDirs.has(relative(proj.root, p))) continue;
    if (statSync(p).isDirectory()) cmakeFiles(proj, p, out);
    // A fetch shared between the main tree and the fuzz build lives in
    // external/fetch-<name>.cmake, read like a CMakeLists.txt.
    else if (name === "CMakeLists.txt" || /^fetch-.*\.cmake$/.test(name)) out.push(p);
  }
  return out;
}

// FetchContent_Declare(<name> ... GIT_REPOSITORY <url> GIT_TAG <tag> ...)
function fetches(proj) {
  const found = [];
  for (const file of cmakeFiles(proj)) {
    const text = readFileSync(file, "utf8");
    for (const m of text.matchAll(/^\s*FetchContent_Declare\(\s*(\S+)([^)]*)\)/gm)) {
      const tag = /GIT_TAG\s+(\S+)/.exec(m[2])?.[1];
      const url = /GIT_REPOSITORY\s+(\S+)/.exec(m[2])?.[1];
      found.push({ name: m[1], tag, url, file: relative(proj.root, file) });
    }
  }
  return found;
}

// CMake's options and their defaults: option(NAME "help" ON|OFF), from the
// top-level CMakeLists.txt. What a default build turns on.
function cmakeOptions(proj) {
  const options = new Map();
  if (!existsSync(join(proj.root, "CMakeLists.txt"))) return options;
  const text = readFileSync(join(proj.root, "CMakeLists.txt"), "utf8");
  const re = new RegExp(`^\\s*option\\(\\s*(${proj.optionPrefix}[A-Z0-9_]+)\\s+"(?:[^"\\\\]|\\\\.)*"\\s+(ON|OFF)\\s*\\)`, "gm");
  for (const m of text.matchAll(re)) {
    options.set(m[1], m[2] === "ON");
  }
  return options;
}

// The version a vendored file states: the pattern's capture groups, joined
// with dots when there are several (a header that spells MAJOR, MINOR and
// BUILD on three lines), except that a group starting with "-" or "+" is a
// pre-release or build suffix and is appended as it is, and an empty group is
// left out. null when the pattern matches nothing.
function versionIn(proj, file, pattern) {
  const full = join(proj.root, file);
  if (!existsSync(full)) return null;
  return versionFrom(readFileSync(full, "utf8"), pattern);
}
function versionFrom(text, pattern) {
  const m = new RegExp(pattern, "m").exec(text);
  if (!m) return null;
  return m.slice(1).filter((g) => g !== "").reduce((v, g) => (/^[-+]/.test(g) ? v + g : v ? `${v}.${g}` : g), "");
}

function check(proj = project()) {
  const { components } = proj.list;
  const options = cmakeOptions(proj);
  const problems = [];
  // All entries, nested ones included. A nested entry is compiled wherever its parent is, so only top-level entries
  // have targets and options.
  const listed = components.flatMap(withInner);
  const inner = new Set(components.flatMap((c) => (c.components ?? []).flatMap(withInner)));
  const paths = listed.map((c) => prop(c, "path")).filter(Boolean);
  // Ancestors: code we forked and maintain as our own. Their path, version and
  // upstream commit are checked like any entry's, but they have no targets and
  // scan skips them.
  const ancestors = proj.list.metadata?.component?.pedigree?.ancestors ?? [];
  // Ancestors of our own files (a component's pedigree.ancestors). They are upstream files, not in this tree, so
  // they have no path; check only their version and upstream commit.
  const adaptedFrom = listed.flatMap((c) => c.pedigree?.ancestors ?? []);

  for (const c of [...listed, ...ancestors, ...adaptedFrom]) {
    const p = prop(c, "path");
    if (p && !existsSync(join(proj.root, p))) problems.push(`${c.name}: ${p} does not exist`);
    // clockwork:build-path: where a build puts code it fetches or builds (a clone made by a build script, or one build
    // per architecture; comma-separated). These directories don't exist in a clean checkout.
    if (!p && !prop(c, "fetch") && !prop(c, "build-path") && !prop(c, "toolchain") && !adaptedFrom.includes(c)) {
      problems.push(`${c.name}: neither clockwork:path nor clockwork:fetch`);
    }
    // clockwork:toolchain: code that comes with the compiler and is linked into everything it builds (Emscripten's
    // system libraries, and the libraries nested in that entry). It is in no project's tree. The entry for the
    // toolchain itself has no clockwork:toolchain_file: its version is read from a file in the tree that pins the toolchain
    // (clockwork:version_file). A nested entry names the file of the installed toolchain that records its version
    // (clockwork:toolchain_file, several comma-separated, and clockwork:toolchain_pattern). `target --build` reads
    // those files: see checkToolchain().
    const toolchain = prop(c, "toolchain");
    if (toolchain && toolchain !== "emscripten") problems.push(`${c.name}: clockwork:toolchain is "${toolchain}", and the only toolchain this script reads is emscripten`);
    if (toolchain && !!prop(c, "toolchain_file") !== !!prop(c, "toolchain_pattern")) {
      problems.push(`${c.name}: clockwork:toolchain_file and clockwork:toolchain_pattern go together`);
    }
    if (toolchain && !prop(c, "toolchain_file") && !(prop(c, "version_file") && prop(c, "version_pattern"))) {
      problems.push(`${c.name}: a toolchain's entry needs clockwork:version_file and clockwork:version_pattern, naming where the tree pins the toolchain's version`);
    }
    // A vendored entry's version is what its source says, read every time;
    // code with no release versions is versioned by its upstream commit
    // (clockwork:version_from = upstream_commit).
    const vfile = prop(c, "version_file");
    const vpat = prop(c, "version_pattern");
    const commit = prop(c, "upstream_commit");
    if (isOwn(c)) {
      if (c.version) problems.push(`${c.name}: own code must have no version in the list (target sets it to the document's version)`);
    } else if (prop(c, "version_from") === "upstream_commit") {
      if (!commit || c.version !== commit.slice(0, 7)) problems.push(`${c.name}: versioned by its upstream commit, but ${c.version} is not the first seven characters of it`);
    } else if (p && !prop(c, "fetch") && !(vfile && vpat)) {
      problems.push(`${c.name}: vendored, but no clockwork:version_file and clockwork:version_pattern to read its version from`);
    } else if (vfile && vpat) {
      const found = versionIn(proj, vfile, vpat);
      if (found === null) problems.push(`${c.name}: ${vpat} matches nothing in ${vfile}`);
      else if (found !== c.version) problems.push(`${c.name}: ${vfile} says ${found}, the list says ${c.version}`);
    }
    // A fork whose source records the upstream commit it is synced to
    // (clockwork:commit_file, clockwork:commit_pattern): the list's commit
    // must be that one.
    const cfile = prop(c, "commit_file");
    const cpat = prop(c, "commit_pattern");
    if (cfile && cpat) {
      const recorded = versionIn(proj, cfile, cpat);
      if (recorded === null) problems.push(`${c.name}: ${cpat} matches nothing in ${cfile}`);
      else if (!commit || !commit.startsWith(recorded)) problems.push(`${c.name}: ${cfile} records upstream commit ${recorded}, the list records ${commit ?? "none"}`);
    }
    if (commit && !/^[0-9a-f]{40}$/.test(commit)) problems.push(`${c.name}: clockwork:upstream_commit is not a full commit id`);
    // The files target --notices reads for this entry (see withNotice()).
    for (const key of ["licence_file", "notice_file"]) {
      for (const f of namedFiles(c, key)) {
        if (!existsSync(join(proj.root, f))) problems.push(`${c.name}: clockwork:${key} names ${f}, which does not exist`);
      }
    }
    // clockwork:submodule: the entry's commit must match the checked-out commit, so bumping the submodule needs a
    // matching change to the list.
    if (prop(c, "submodule") === "yes") {
      const at = p ? checkedOut(join(proj.root, p)) : null;
      if (!at) problems.push(`${c.name}: clockwork:submodule, but ${p ?? "it has no path, so it"} is not a git checkout of its own`);
      else if (at !== commit) problems.push(`${c.name}: ${p} is checked out at ${at.slice(0, 7)}, the list records ${commit ? commit.slice(0, 7) : "none"}`);
    }
    if (ancestors.includes(c) || adaptedFrom.includes(c)) continue;
    // Which builds compile it in: targets, and the options that include or exclude it.
    if (!inner.has(c)) {
      const targets = prop(c, "targets");
      if (!targets) problems.push(`${c.name}: no clockwork:targets (native, web, windows, cargo, or none)`);
      else for (const t of targets.split(",")) {
        if (!["native", "web", "windows", "cargo", "none"].includes(t.trim())) problems.push(`${c.name}: unknown target "${t}" in clockwork:targets`);
      }
      // "cargo": a crate the product's Cargo manifest reaches through a path dependency. It goes only in the documents
      // whose resolve reaches it.
      if (targets?.split(",").some((t) => t.trim() === "cargo")) {
        if (targets.trim() !== "cargo") problems.push(`${c.name}: clockwork:targets "cargo" goes alone: cargo's resolve decides where it is`);
        if (!proj.cargoManifest) problems.push(`${c.name}: clockwork:targets "cargo", but the list names no clockwork:cargo-manifest to resolve it`);
        if (!p || !existsSync(join(proj.root, p, "Cargo.toml"))) problems.push(`${c.name}: clockwork:targets "cargo", but ${p ?? "it has no path, and"} holds no Cargo.toml`);
      }
      for (const key of ["option", "unless"]) {
        const o = prop(c, key);
        if (o && !options.has(o)) problems.push(`${c.name}: clockwork:${key} names ${o}, which CMakeLists.txt does not define`);
      }
    }
    // How `scan` will look it up.
    if (!lookup(c)) problems.push(`${c.name}: no clockwork:upstream_commit or clockwork:advisory_search, so scan could not look it up`);
  }

  for (const dir of proj.vendorDirs) {
    for (const name of readdirSync(join(proj.root, dir))) {
      if (OWN.some((re) => re.test(name))) continue;
      const p = `${dir}/${name}`;
      // Covered by an entry for it, for something inside it, or for the
      // vendor directory itself when that is one component. An entry for a
      // directory holding a vendor directory (a fork that carries other
      // projects' code) does not cover what is vendored inside it.
      const covered = paths.some((q) => q === p || q.startsWith(`${p}/`) || q === dir)
        || listed.some((c) => c.pedigree?.patches?.some((x) => x.diff?.url === p));
      if (!covered) problems.push(`${p}: vendored, but not in docs/components.cdx.json`);
    }
  }

  // Files and directories named in the settings must exist.
  if (proj.cargoManifest && !existsSync(join(proj.root, proj.cargoManifest))) problems.push(`clockwork:cargo-manifest: ${proj.cargoManifest} does not exist`);
  for (const d of proj.npmDirs ?? []) {
    for (const f of ["package.json", "package-lock.json"]) {
      if (!existsSync(join(proj.root, d, f))) problems.push(`clockwork:npm: ${join(d, f)} does not exist`);
    }
  }
  for (const d of proj.ownDirs) if (!existsSync(join(proj.root, d))) problems.push(`clockwork:own-dirs: ${d} does not exist`);

  for (const f of fetches(proj)) {
    const c = components.find((x) => prop(x, "fetch") === f.name);
    if (!c) { problems.push(`${f.file}: FetchContent_Declare(${f.name}) is not in docs/components.cdx.json`); continue; }
    if (f.tag && c.version !== f.tag) problems.push(`${f.name}: the build fetches ${f.tag}, the list says ${c.version}`);
    const vcs = c.externalReferences?.find((r) => r.type === "vcs")?.url;
    if (f.url && vcs && vcs.replace(/\.git$/, "") !== f.url.replace(/\.git$/, "")) {
      problems.push(`${f.name}: the build fetches ${f.url}, the list says ${vcs}`);
    }
  }

  if (problems.length) {
    for (const p of problems) console.error(`sbom: ${p}`);
    process.exit(1);
  }
  console.log(`sbom: ${proj.name}: ${listed.length} components${ancestors.length ? `, ${ancestors.length} ancestor(s)` : ""}, every vendored path and fetch accounted for`);
}

// ---------------------------------------------------------------------------
// Notices (target --notices)
// ---------------------------------------------------------------------------

// A licence file in a component's folder, by its name.
const LICENCE_FILE = /^(licen[cs]e|copying|copyright|notice|unlicense|mit-licen[cs]e)/i;

// The licences licencesIn() recognises, each by words that only that licence's text has. The words are matched
// against the text with every run of white space made one space, so a file's line breaks don't matter. The GNU
// licences are named without -only or -or-later: one text serves both.
const LICENCE_WORDS = [
  ["AGPL-3.0", /GNU AFFERO GENERAL PUBLIC LICENSE Version 3/],
  ["GPL-3.0", /GNU GENERAL PUBLIC LICENSE Version 3/],
  ["GPL-2.0", /GNU GENERAL PUBLIC LICENSE Version 2/],
  ["LGPL-3.0", /GNU LESSER GENERAL PUBLIC LICENSE Version 3/],
  ["LGPL-2.1", /GNU LESSER GENERAL PUBLIC LICENSE Version 2\.1/],
  ["LGPL-2.0", /GNU LIBRARY GENERAL PUBLIC LICENSE Version 2/],
  ["Apache-2.0", /Apache License Version 2\.0, January 2004/],
  ["LLVM-exception", /LLVM Exceptions to the Apache 2\.0 License/],
  ["MPL-2.0", /Mozilla Public License,? [Vv]ersion 2\.0/],
  ["EPL-2.0", /Eclipse Public License - v 2\.0/],
  ["MIT", /Permission is hereby granted, free of charge, to any person obtaining a copy of this software and associated documentation files/i],
  ["ISC", /Permission to use, copy, modify, and\/or distribute this software for any purpose with or without fee is hereby granted, provided/i],
  ["HPND", /Permission to use, copy, modify, and distribute this software and its documentation for any purpose and without fee is hereby granted/i],
  ["BSD", /Redistribution and use in source and binary forms/i],
  ["Zlib", /must not be misrepresented; you must not claim that you wrote the original software/i],
  ["BSL-1.0", /Boost Software License - Version 1\.0/],
  ["Unicode-3.0", /UNICODE LICENSE V3/],
  ["Unicode-DFS-2016", /UNICODE, INC\. LICENSE AGREEMENT - DATA FILES AND SOFTWARE/],
  ["NCSA", /University of Illinois\/NCSA Open Source License/],
  ["CC0-1.0", /CC0 1\.0 Universal/],
  ["Unlicense", /This is free and unencumbered software released into the public domain/],
  ["Ruby", /You can redistribute it and\/or modify it under either the terms of the/],
  ["Bitstream-Vera", /Bitstream Vera License/i],
];
// The words of a BSD licence's third clause. A BSD text without them is the two-clause licence.
const BSD_THIRD_CLAUSE = /neither the names? of|may not be used to endorse or promote|be used to endorse or promote products/i;

// Returns the SPDX ids of the licences whose text `text` holds, in the order they first appear. One file can hold
// several (a dual-licensed project's single LICENSE, or a file that adds the terms of code it bundles), and a file
// that only names its licences holds none.
export function licencesIn(text) {
  const flat = text.replace(/\s+/g, " ");
  const found = [];
  for (const [id, words] of LICENCE_WORDS) {
    const at = flat.search(words);
    if (at >= 0) found.push([id === "BSD" ? (BSD_THIRD_CLAUSE.test(flat) ? "BSD-3-Clause" : "BSD-2-Clause") : id, at]);
  }
  return found.sort((a, b) => a[1] - b[1]).map(([id]) => id);
}

// Words a licence's own terms put after "copyright", which make a line part of the terms and not a notice; the two
// placeholders a template licence leaves for the year and the owner; and the line with which the GNU licences state
// who holds the copyright of the licence text itself.
const NOT_A_NOTICE = /\[yyyy\]|\{yyyy\}|<year>|\[name of copyright owner\]|copyright (notice|license|owner|holders|and|law)|free software foundation/i;
// The first words of a licence's terms. A component's own copyright notice comes before them.
const TERMS_START = /permission is hereby granted|redistribution and use in source and binary forms|terms and conditions for use, reproduction|permission to use, copy, modify|this software is provided ['‘’"]?as[- ]is|you can redistribute it and\/or modify|this (program|library) is free software/i;
// The marks that start a line of a comment or a Markdown list, which are not part of a notice written there.
const LINE_MARKS = /^[\s*#/-]+/;

// True for a copyright notice: "(c)" or "©" and a year, or the word "copyright" followed by "(c)", "©", a year or a
// name. "copyright on the Program", in a licence's terms, is not one.
function isCopyrightLine(line) {
  const l = line.replace(LINE_MARKS, "").trim();
  if (l.length >= 160 || NOT_A_NOTICE.test(l)) return false;
  return /^(©|\(c\)\s*\d)/i.test(l) || /^copyright\b\s*(\([cC]\)|©|\d|[A-Z])/.test(l.replace(/^copyright/i, "copyright"));
}

// Returns a component's own copyright lines from the text of its licence file, or of a file with its notice (a
// README, a source file's header): each once, without comment marks. Those are the lines before the licence's terms
// begin, and the lines a project fills in below "END OF TERMS AND CONDITIONS" in the Apache License's appendix. A
// copyright line anywhere else is about code the component bundles (musl's file lists such notices file by file),
// and it stays in the text where it is.
export function ownCopyright(text) {
  const lines = text.replace(/\r/g, "").split("\n");
  const start = lines.findIndex((l) => TERMS_START.test(l));
  const end = lines.findIndex((l) => /END OF TERMS AND CONDITIONS/.test(l));
  const own = lines.filter((l, i) => isCopyrightLine(l) && (start < 0 || i < start || (end >= 0 && i > end)));
  return [...new Set(own.map((l) => l.replace(LINE_MARKS, "").trim()))];
}

// The licence files directly in a component's folder, in name order.
function licenceFiles(dir) {
  return readdirSync(dir).filter((f) => LICENCE_FILE.test(f) && statSync(join(dir, f)).isFile()).sort().map((f) => join(dir, f));
}

// A component's CycloneDX `evidence`: each licence file whole, named "file: <its name>" with the licences its text
// holds in clockwork:licences (comma-separated, as licencesIn() names them), and the component's own copyright lines
// from those files and from `noticeFiles`, which are read for their copyright lines only. Returns null when there is
// neither a file nor a line.
function licenceEvidence(files, noticeFiles = []) {
  const read = (f) => readFileSync(f, "utf8");
  const licenses = files.map((f) => ({ license: {
    name: `file: ${basename(f)}`,
    text: { contentType: "text/plain", content: read(f) },
    properties: [{ name: "clockwork:licences", value: licencesIn(read(f)).join(",") }],
  } }));
  const copyright = [...new Set([...files, ...noticeFiles].flatMap((f) => ownCopyright(read(f))))].map((text) => ({ text }));
  if (!licenses.length && !copyright.length) return null;
  return { ...(licenses.length ? { licenses } : {}), ...(copyright.length ? { copyright } : {}) };
}

// The people a package names as its authors, as CycloneDX `authors`, without their e-mail addresses: the documents
// are published. A reader of the documents shows them for a package whose files carry no copyright line. An author
// is written "Name <e-mail> (web address)", either of the last two optional, so the name is what comes before the
// first < or (.
function authorsOf(names) {
  const authors = names.map((n) => n.split(/[<(]/)[0].trim()).filter(Boolean).map((name) => ({ name }));
  return authors.length ? { authors } : {};
}

// The files a list entry names in clockwork:licence_file or clockwork:notice_file (comma-separated paths from the
// project's root).
const namedFiles = (c, name) => (prop(c, name) ?? "").split(",").map((f) => f.trim()).filter(Boolean);

// A list entry with its evidence, and each entry nested in it with its own. Its licence files are the files
// clockwork:licence_file names, or else the licence files in its clockwork:path when that is a folder. An entry for
// code that is not in the tree (fetched by the build, or part of the toolchain) names a copy kept in the tree, or
// names none and states its notice in `copyright`. Copyright lines are also read from the files clockwork:notice_file
// names. An entry with a `copyright` of its own keeps that, and no lines are gathered for it.
function withNotice(proj, c) {
  const at = (f) => join(proj.root, f);
  const named = namedFiles(c, "licence_file").map(at);
  const dir = prop(c, "path") ? at(prop(c, "path")) : null;
  const files = named.length ? named : dir && existsSync(dir) && statSync(dir).isDirectory() ? licenceFiles(dir) : [];
  const evidence = licenceEvidence(files, c.copyright ? [] : namedFiles(c, "notice_file").map(at));
  if (evidence && c.copyright) delete evidence.copyright;
  return {
    ...c,
    ...(evidence && Object.keys(evidence).length ? { evidence } : {}),
    ...(c.components ? { components: c.components.map((x) => withNotice(proj, x)) } : {}),
  };
}

// ---------------------------------------------------------------------------
// Per-target documents
// ---------------------------------------------------------------------------

// The cargo features CMake turns on for a default build (CMakeLists.txt,
// CLOCKWORK_RUST_FEATURES), from the option defaults.
function cargoFeatures(options, windows) {
  const f = [];
  if (options.get("CLOCKWORK_MIDI")) { f.push("midi"); if (windows) f.push("winrt"); }
  if (options.get("CLOCKWORK_GAMEPAD")) f.push("gamepad");
  if (options.get("CLOCKWORK_OSC")) f.push("osc", "comms");
  if (options.get("CLOCKWORK_SCHEDULER")) f.push("schedule");
  return f;
}

// cargo's licence field is an SPDX expression, except the legacy "A/B" form.
function cargoLicence(pkg) {
  if (pkg.license) return pkg.license.includes("/") && !pkg.license.includes(" ") ? pkg.license.split("/").join(" OR ") : pkg.license;
  if (pkg.license_file) return `LicenseRef-${pkg.name}-license-file`;
  return undefined;
}

// The packages a build of `manifest` compiles for `triple`: cargo's resolve graph walked from the root over normal and
// build dependencies (not dev), for that platform. Returns cargo's package records, each with its source (none for a
// path dependency) and manifest path, and with `buildOnly` true when the package is not in the program: it is reached
// only through a build dependency, or through a proc-macro crate, which cargo compiles for the machine that builds
// the program and runs inside the compiler.
// `usedBy` names the project's own crates (isOwn(): by default every path dependency) that have the package in the
// program by a route through no other crate of the project's own.
function cargoPackages(manifest, triple, features, isOwn = (p) => !p.source) {
  const args = ["metadata", "--format-version", "1", "--locked", "--manifest-path", manifest, "--filter-platform", triple];
  if (features) args.push("--no-default-features", "--features", features.join(","));
  const meta = JSON.parse(execFileSync("cargo", args, { encoding: "utf8", maxBuffer: 64 << 20 }));
  const byId = new Map(meta.packages.map((p) => [p.id, p]));
  const nodes = new Map(meta.resolve.nodes.map((n) => [n.id, n]));
  const seen = new Set();
  const queue = [meta.resolve.root];
  while (queue.length) {
    const id = queue.shift();
    if (seen.has(id)) continue;
    seen.add(id);
    for (const d of nodes.get(id)?.deps ?? []) {
      if (d.dep_kinds.some((k) => k.kind === null || k.kind === "build")) queue.push(d.pkg);
    }
  }
  const inProgram = new Set();
  const isMacro = (id) => byId.get(id).targets.some((t) => t.kind.includes("proc-macro"));
  const normal = [meta.resolve.root];
  while (normal.length) {
    const id = normal.shift();
    if (inProgram.has(id) || isMacro(id)) continue;
    inProgram.add(id);
    for (const d of nodes.get(id)?.deps ?? []) {
      if (d.dep_kinds.some((k) => k.kind === null)) normal.push(d.pkg);
    }
  }
  // usedBy: from each of the project's own crates, the packages it reaches before another of its own.
  const usedBy = new Map();
  for (const own of [...inProgram].filter((id) => isOwn(byId.get(id)))) {
    const reached = new Set();
    const from = (id) => (nodes.get(id)?.deps ?? []).filter((d) => d.dep_kinds.some((k) => k.kind === null)).map((d) => d.pkg);
    const next = from(own);
    while (next.length) {
      const id = next.shift();
      if (reached.has(id) || isMacro(id) || isOwn(byId.get(id))) continue;
      reached.add(id);
      usedBy.set(id, [...(usedBy.get(id) ?? []), byId.get(own).name]);
      next.push(...from(id));
    }
  }
  return [...seen].map((id) => ({ ...byId.get(id), buildOnly: !inProgram.has(id), usedBy: (usedBy.get(id) ?? []).sort() }));
}

// clockwork:used-by, a property --notices adds to a crate: the names (comma-separated) of the project's own crates
// that use it (cargoPackages()). A product with several parts can tell from it which part a crate belongs to.
const usedByProperty = (p) => ({ name: "clockwork:used-by", value: p.usedBy.join(",") });

// A crates.io package as a component. With `notices` (target --notices) it also carries its authors and the evidence
// in the licence files of its source folder, and a package that is not in the program (cargoPackages()) has the
// CycloneDX scope "excluded".
function crateComponent(p, notices) {
  const licence = cargoLicence(p);
  const evidence = notices ? licenceEvidence(licenceFiles(dirname(p.manifest_path))) : null;
  return {
    type: "library",
    "bom-ref": `pkg:cargo/${p.name}@${p.version}`,
    name: p.name,
    version: p.version,
    purl: `pkg:cargo/${p.name}@${p.version}`,
    ...(licence ? { licenses: [{ expression: licence }] } : {}),
    ...(p.repository ? { externalReferences: [{ type: "vcs", url: p.repository }] } : {}),
    ...(notices && p.buildOnly ? { scope: "excluded" } : {}),
    ...(notices ? authorsOf(p.authors ?? []) : {}),
    ...(evidence ? { evidence } : {}),
    ...(notices && p.usedBy.length ? { properties: [usedByProperty(p)] } : {}),
  };
}

// The third-party crates of clockwork's Rust umbrella. Workspace members are clockwork's own code, not components.
function cargoComponents(proj, manifest, triple, features, members, notices) {
  return cargoPackages(join(proj.root, manifest), triple, features).filter((p) => !members.has(p.name)).map((p) => crateComponent(p, notices));
}

// A product's crates: what its own lockfile resolves for `triple`, with the features its manifest enables. Each
// crates.io package becomes a component, and each path dependency is checked as the header describes. Also returns
// the list entries of the forks it reaches.
function productCrates(proj, triple, pinRoots, notices) {
  const root = canonical(proj.root);
  const forks = new Map(proj.list.components.filter((c) => prop(c, "targets") === "cargo")
    .map((c) => [canonical(join(proj.root, prop(c, "path"))), c]));
  const vendor = proj.vendorDirs.map((d) => canonical(join(proj.root, d)));
  const crates = [];
  const entries = [];
  const isOwn = (p) => !p.source && !forks.has(canonical(dirname(p.manifest_path)));
  for (const p of cargoPackages(join(proj.root, proj.cargoManifest), triple, null, isOwn)) {
    if (p.source) {
      if (!/^(registry|sparse)\+.*crates\.io/.test(p.source)) throw new Error(`${p.name} ${p.version}: from ${p.source}, which has no crates.io purl`);
      crates.push(crateComponent(p, notices));
      continue;
    }
    const dir = canonical(dirname(p.manifest_path));
    if (forks.has(dir)) {
      const fork = forks.get(dir);
      entries.push(!notices ? fork : {
        ...fork,
        ...(p.buildOnly ? { scope: "excluded" } : {}),
        ...(p.usedBy.length ? { properties: [...(fork.properties ?? []), usedByProperty(p)] } : {}),
      });
    }
    else if (pinRoots.some((r) => within(dir, r))) continue;
    else if (within(dir, root) && !vendor.some((v) => within(dir, v))) continue;
    else throw new Error(`${p.name} ${p.version}: a path dependency (${dir}) that no list accounts for`);
  }
  return { crates, entries };
}

// The npm packages a package directory ships: package.json's `dependencies`, resolved transitively through
// package-lock.json. devDependencies are never included. With `notices` (target --notices) each also carries its
// author and the evidence in the licence files of its installed folder, and a package that is not installed there
// stops the run.
function npmComponents(dir, notices) {
  if (!existsSync(join(dir, "package.json"))) return [];
  const pkg = JSON.parse(readFileSync(join(dir, "package.json"), "utf8"));
  const lock = JSON.parse(readFileSync(join(dir, "package-lock.json"), "utf8"));
  const out = [];
  const seen = new Set();
  const queue = Object.keys(pkg.dependencies ?? {});
  while (queue.length) {
    const name = queue.shift();
    if (seen.has(name)) continue;
    seen.add(name);
    const entry = lock.packages[`node_modules/${name}`];
    if (!entry) throw new Error(`package-lock.json has no entry for ${name}`);
    const purl = `pkg:npm/${name.replace(/^@/, "%40")}@${entry.version}`;
    const installed = join(dir, "node_modules", name);
    if (notices && !existsSync(join(installed, "package.json"))) {
      throw new Error(`${name} ${entry.version}: not installed in ${join(dir, "node_modules")}, so its licence files cannot be read (run npm ci there)`);
    }
    const author = notices ? JSON.parse(readFileSync(join(installed, "package.json"), "utf8")).author : null;
    const evidence = notices ? licenceEvidence(licenceFiles(installed)) : null;
    out.push({
      type: "library",
      "bom-ref": purl,
      name,
      version: entry.version,
      purl,
      ...(entry.license ? { licenses: [{ expression: entry.license }] } : {}),
      ...(author ? authorsOf([author.name ?? author]) : {}),
      ...(evidence ? { evidence } : {}),
    });
    queue.push(...Object.keys(entry.dependencies ?? {}));
  }
  return out;
}

// The hand-listed entries a default build of `target` compiles in: the
// target kind is among the entry's targets, its including option (if any)
// defaults ON, and its excluding option (if any) defaults OFF.
function vendoredComponents(list, target, options) {
  return list.components.filter((c) => {
    const targets = (prop(c, "targets") ?? "").split(",").map((t) => t.trim());
    const kinds = [target.kind, ...(target.windows ? ["windows"] : [])];
    if (!targets.some((t) => kinds.includes(t))) return false;
    const option = prop(c, "option");
    if (option && !options.get(option)) return false;
    const unless = prop(c, "unless");
    if (unless && options.get(unless)) return false;
    return true;
  });
}

function workspaceMembers(proj) {
  if (!proj.cargo) return new Set();
  const meta = JSON.parse(execFileSync("cargo", ["metadata", "--format-version", "1", "--no-deps", "--locked",
    "--manifest-path", join(proj.root, "rust", "Cargo.toml")], { encoding: "utf8", maxBuffer: 64 << 20 }));
  return new Set(meta.packages.map((p) => p.name));
}

// A pinned project as a component of the project that pins it: versioned by
// the pinned commit, and referring by BOM-Link to its document for the target.
function pinnedComponent(pinProj, commit, doc, file) {
  const subject = pinProj.list.metadata.component;
  return {
    type: "library",
    "bom-ref": `${pinProj.name}@${commit}`,
    name: pinProj.name,
    version: commit.slice(0, 7),
    ...(subject.licenses ? { licenses: subject.licenses } : {}),
    externalReferences: [
      ...(subject.externalReferences ?? []),
      { type: "bom", url: `urn:cdx:${doc.serialNumber.replace(/^urn:uuid:/, "")}/${doc.version}`, comment: basename(file) },
    ],
    properties: [{ name: "clockwork:upstream_commit", value: commit }],
  };
}

function shortCommit(root) {
  try { return execFileSync("git", ["-C", root, "rev-parse", "--short=7", "HEAD"], { encoding: "utf8", stdio: ["ignore", "pipe", "ignore"] }).trim(); }
  catch { return "unversioned"; }
}

function targetDocument(proj, name, version, options, members, pinned, optionsNote, pinRoots, notices) {
  const target = TARGETS[name];
  // CLOCKWORK_RUST off: no umbrella. The Rust program links the crates itself, and its own document lists them.
  const umbrella = proj.cargo && options.get("CLOCKWORK_RUST") !== false;
  const features = umbrella ? cargoFeatures(options, target.windows) : [];
  let crates = umbrella ? cargoComponents(proj, "rust/clockwork-native/Cargo.toml", target.triple, features, members, notices) : [];
  if (proj.cargo && target.subsystems) {
    for (const crate of ["clockwork-midi", "clockwork-gamepad"]) {
      crates = crates.concat(cargoComponents(proj, `rust/${crate}/Cargo.toml`, target.subsystems, null, members, notices));
    }
  }
  const product = proj.cargoManifest ? productCrates(proj, target.triple, pinRoots, notices) : { crates: [], entries: [] };
  crates = crates.concat(product.crates);
  const npm = target.npm === false ? [] : (proj.npmDirs ?? (target.kind === "web" ? ["."] : [])).flatMap((d) => npmComponents(join(proj.root, d), notices));
  // Give our own code the document's version, or the tree's short commit when no version is given.
  const ownVersion = version ?? proj.list.metadata.component.version ?? shortCommit(proj.root);
  const vendored = [...vendoredComponents(proj.list, target, options), ...product.entries]
    .map((c) => (isOwn(c) ? { ...c, version: ownVersion } : c))
    .map((c) => (notices ? withNotice(proj, c) : c));
  vendored.push(...pinned);

  // One entry per name@version. The hand-listed entry wins: a cargo path
  // dependency such as the midir fork reaches cargo with no licence, no
  // upstream and no word of what clockwork changed.
  const byKey = new Map();
  for (const c of [...crates, ...npm, ...vendored]) {
    const key = `${c.name}@${c.version}`;
    // Listed twice (the engine and a subsystem module both use it): it is in the build unless neither has it in theirs.
    const inBuild = byKey.has(key) && (byKey.get(key).scope !== "excluded" || c.scope !== "excluded");
    byKey.set(key, inBuild && c.scope === "excluded" ? (({ scope, ...rest }) => rest)(c) : c);
  }
  const components = [...byKey.values()].sort((a, b) => a.name.localeCompare(b.name) || a.version.localeCompare(b.version));

  const subject = { ...proj.list.metadata.component, ...(version ? { version } : {}) };
  return {
    $schema: "http://cyclonedx.org/schema/bom-1.6.schema.json",
    bomFormat: "CycloneDX",
    specVersion: "1.6",
    serialNumber: `urn:uuid:${randomUUID()}`,
    version: 1,
    metadata: {
      timestamp: new Date().toISOString(),
      component: subject,
      properties: [
        { name: "clockwork:target", value: name },
        { name: "clockwork:triple", value: target.triple },
        ...(umbrella ? [{ name: "clockwork:cargo-features", value: features.join(",") }] : []),
        ...(proj.cargoManifest ? [{ name: "clockwork:cargo-manifest", value: proj.cargoManifest }] : []),
        { name: "clockwork:build-options", value: optionsNote },
      ],
    },
    components,
  };
}

// A build with other options (`--option NAME=ON|OFF`) is a different product
// and gets its own document, named by `--variant`: clockwork-linux-x64-deb for
// Debian's package, which turns the plugin hosts off. One configure builds a
// project and its pins, so an override applies to every project in the chain
// that defines the option (SuperSonic's -DCLOCKWORK_PLUGINS=OFF is
// clockwork's option); one that none of them defines is a mistake. With
// `--build`, every option is read from the build's CMakeCache.txt instead.
function withOverrides(options, overrides) {
  const out = new Map(options);
  for (const [k, v] of overrides) if (out.has(k)) out.set(k, v);
  return out;
}

// CMake's true constants: ON, YES, TRUE, Y and a non-zero number.
const cmakeTrue = (v) => /^(on|yes|true|y|0*[1-9]\d*)$/i.test(v.trim());

// The options a build was configured with: each option the project defines, with its value from the build's
// CMakeCache.txt, or its default if the cache has no entry (a configure caches every option() it reaches).
function fromCache(options, cache) {
  const out = new Map(options);
  for (const k of options.keys()) if (cache.has(k)) out.set(k, cmakeTrue(cache.get(k)));
  return out;
}

// Parses a CMakeCache.txt's NAME[:TYPE]=VALUE lines into a map by name.
function readCache(file) {
  const cache = new Map();
  for (const line of readFileSync(file, "utf8").split(/\r?\n/)) {
    const m = /^([A-Za-z0-9_.+-]+)(?::[A-Z]+)?=(.*)$/.exec(line);
    if (m) cache.set(m[1], m[2]);
  }
  return cache;
}

// A summary of the build's options for the document. It contains no paths: documents are published, and a path would
// identify the machine that made it.
function optionsNote(defaults, options, build) {
  if (build.cache) {
    const changed = [...options].filter(([k, v]) => defaults.get(k) !== v).map(([k, v]) => `${k}=${v ? "ON" : "OFF"}`);
    return `the build's CMakeCache.txt: ${changed.length ? changed.join(", ") : "every option at its default"}`;
  }
  return build.overrides.length
    ? "CMakeLists.txt defaults, " + build.overrides.map(([k, v]) => k + "=" + (v ? "ON" : "OFF")).join(", ")
    : "CMakeLists.txt defaults";
}

// Every CMake option the project and its pins define.
function definedOptions(proj, out = new Set()) {
  for (const k of cmakeOptions(proj).keys()) out.add(k);
  for (const path of proj.pins) definedOptions(project(join(proj.root, path)), out);
  return out;
}

// Builds the documents of each target in `names` for a project, after those of every project it pins, recursively.
// Each document lists the project's direct pins as components that refer to the pins' documents. A project reached
// twice at the same commit (two pins that both pin clockwork) is built once; reached at two different commits, the
// run fails, because both would write the same file. Returns each target's document and file name, and adds each to
// `writes`.
function target(proj, names, outdir, version, build, done = new Map(), writes = []) {
  const defaults = cmakeOptions(proj);
  const options = build.cache ? fromCache(defaults, build.cache) : withOverrides(defaults, build.overrides);
  const members = workspaceMembers(proj);
  const pinRoots = pinnedProjects(proj).map((p) => canonical(p.root));
  const pins = proj.pins.map((path) => {
    const root = join(proj.root, path);
    const commit = execFileSync("git", ["-C", root, "rev-parse", "HEAD"], { encoding: "utf8" }).trim();
    const pin = project(root);
    const seen = done.get(pin.name);
    if (seen && seen.commit !== commit) {
      throw new Error(`${pin.name} is pinned at ${seen.commit.slice(0, 7)} and at ${commit.slice(0, 7)} (${path})`);
    }
    const docs = seen ? seen.docs : target(pin, names, outdir, commit.slice(0, 7), build, done, writes);
    done.set(pin.name, { commit, docs });
    return { pin, commit, docs };
  });
  const written = {};
  for (const name of names) {
    const pinned = pins.map(({ pin, commit, docs }) => pinnedComponent(pin, commit, docs[name].doc, docs[name].file));
    // A target can turn options on (the module target is a build with CLOCKWORK_SANDBOX_MODULE). A build's cache
    // already holds them.
    const implied = Object.entries(TARGETS[name].options ?? {});
    const forTarget = build.cache ? options : withOverrides(options, implied);
    const note = optionsNote(defaults, forTarget, build.cache ? build : { ...build, overrides: [...implied, ...build.overrides] });
    const doc = targetDocument(proj, name, version, forTarget, members, pinned, note, pinRoots, build.notices);
    const file = join(outdir, `${proj.name}-${name}${build.variant ? `-${build.variant}` : ""}.cdx.json`);
    written[name] = { doc, file };
    writes.push({ proj, name, doc, file });
  }
  return written;
}

// Writes <outdir>/<project>-<target>.cdx.json for `which` (one target, or "all": the targets the project ships), plus
// the documents of its pins. With --build, writes nothing unless checkBuild() passes.
function writeTargets(proj, which, outdir, version, build) {
  const names = which === "all" ? proj.targets : [which];
  for (const n of names) if (!TARGETS[n]) throw new Error(`unknown target ${n}; one of ${Object.keys(TARGETS).join(", ")}`);
  const known = definedOptions(proj);
  for (const [k] of build.overrides) {
    if (!known.has(k)) throw new Error(`--option ${k} names an option neither ${proj.name} nor its pins define`);
  }
  if (build.dir) {
    // the build must have been configured from a project in this chain, or its options and files don't apply here
    const from = build.cache.get("CMAKE_HOME_DIRECTORY");
    if (!from || ![proj, ...pinnedProjects(proj)].some((p) => canonical(p.root) === canonical(from))) {
      throw new Error(`the build at ${build.dir} was configured from ${from ?? "a source its CMakeCache.txt does not name"}, which is not ${proj.name} or a project it pins`);
    }
  }
  const web = TARGETS[names[0]].kind === "web";
  if (build.dir) {
    // An Emscripten build is the web target's or the module target's, and a native target's build is neither.
    const emscripten = emscriptenOf(build.cache) !== null;
    if (web !== emscripten) throw new Error(`the build at ${build.dir} was ${emscripten ? "" : "not "}configured with Emscripten, and ${names[0]} is ${web ? "" : "not "}an Emscripten target`);
    const isModule = cmakeTrue(build.cache.get("CLOCKWORK_SANDBOX_MODULE") ?? "OFF");
    if (web && isModule !== (names[0] === "module")) throw new Error(`the build at ${build.dir} has CLOCKWORK_SANDBOX_MODULE ${isModule ? "ON" : "OFF"}, so it is the ${isModule ? "module" : "web"} target's build, not ${names[0]}'s`);
  }
  const writes = [];
  target(proj, names, outdir, version, build, new Map(), writes);
  // The documents of the sandbox module a native build links, to write beside the build's documents.
  let linked = null;
  if (build.dir) {
    const these = writes.filter((w) => w.name === names[0]);
    if (!web) linked = linkedModule(these, build);
    const { lines, problems } = checkBuild(these, names[0], build, linked);
    if (web) problems.push(...checkToolchain(these, build));
    for (const l of lines) console.log(l);
    if (problems.length) {
      for (const p of problems) console.error(`sbom: ${p}`);
      throw new Error(`${problems.length} problem${problems.length === 1 ? "" : "s"} with the files the build compiled; nothing written`);
    }
    // A module's documents record a hash of the C its build generated, and linkedModule() compares it with the C a
    // native build compiles.
    if (names[0] === "module") {
      const sha = moduleHash(build.cache.get("CLOCKWORK_SANDBOX_DIR") ?? join(build.dir, "sandbox"));
      for (const { doc } of these) doc.metadata.properties.push({ name: "clockwork:module-sha256", value: sha });
    }
  }
  mkdirSync(outdir, { recursive: true });
  for (const d of linked?.docs ?? []) {
    writeFileSync(join(outdir, d.name), d.text);
    console.log(`sbom: ${relative(proj.root, join(outdir, d.name))}: the linked sandbox module's document, copied`);
  }
  for (const { proj: p, doc, file } of writes) {
    writeFileSync(file, JSON.stringify(doc, null, 2) + "\n");
    const kinds = { cargo: 0, npm: 0, vendored: 0 };
    for (const c of doc.components) kinds[c.purl?.startsWith("pkg:cargo/") ? "cargo" : c.purl?.startsWith("pkg:npm/") ? "npm" : "vendored"]++;
    console.log(`sbom: ${relative(p.root, file)}: ${doc.components.length} components (${kinds.cargo} crates, ${kinds.npm} npm, ${kinds.vendored} vendored)`);
  }
}

// ---------------------------------------------------------------------------
// Checking a build (--build)
// ---------------------------------------------------------------------------

// Splits a command line into words: POSIX quoting, or on Windows the C runtime's rules, where a backslash is literal
// unless it comes before a quote.
function splitCommand(line) {
  const windows = process.platform === "win32";
  const words = [];
  let word = "";
  let started = false;
  let quote = null;
  for (let i = 0; i < line.length; i++) {
    const ch = line[i];
    if (ch === "\\" && (windows ? line[i + 1] === '"' : quote !== "'")) { word += line[++i] ?? ""; started = true; continue; }
    if (quote) { if (ch === quote) quote = null; else word += ch; continue; }
    if (ch === '"' || (!windows && ch === "'")) { quote = ch; started = true; continue; }
    if (/\s/.test(ch)) { if (started) words.push(word); word = ""; started = false; continue; }
    word += ch;
    started = true;
  }
  if (started) words.push(word);
  return words;
}

// The files a compilation database (compile_commands.json) compiles, each with its include directories, as absolute
// paths.
function compiled(db) {
  const out = [];
  for (const e of JSON.parse(readFileSync(db, "utf8"))) {
    const dir = e.directory ?? dirname(db);
    // An argument @<file> names a response file, which holds more arguments. CMake writes one for the include
    // directories of an Emscripten build. Its arguments are read in its place.
    const args = (e.arguments ?? splitCommand(e.command ?? "")).flatMap((a) => {
      if (!a.startsWith("@")) return [a];
      const file = resolve(dir, a.slice(1));
      if (!existsSync(file)) throw new Error(`${db}: ${e.file} is compiled with the response file ${file}, which does not exist`);
      return splitCommand(readFileSync(file, "utf8"));
    });
    // MSVC's spellings (/I, /external:I) only for cl and clang-cl: for other compilers a word starting /I is a path.
    const msvc = /(^|[\\/])(cl|clang-cl)(\.exe)?$/i.test(args[0] ?? "");
    const flag = msvc ? /^(?:[-/]I|[-/]external:I|[-/]imsvc|-isystem)(.*)$/ : /^(?:-I|-isystem|-iquote|-idirafter)(.*)$/;
    const includes = [];
    for (let i = 1; i < args.length; i++) {
      const m = flag.exec(args[i]);
      if (!m) continue;
      const v = m[1] !== "" ? m[1] : args[++i];
      if (v) includes.push(resolve(dir, v));
    }
    out.push({ file: resolve(dir, e.file), includes });
  }
  return out;
}

// A regular expression for a file name, in which * matches any run of characters and every other character matches
// itself.
const nameMatcher = (name) => new RegExp("^" + name.split("*").map((part) => part.replace(/[.+?^${}()|[\]\\]/g, "\\$&")).join(".*") + "$");

// The Emscripten a build was configured with: the folder whose cmake/Modules/Platform/Emscripten.cmake is the build's
// CMAKE_TOOLCHAIN_FILE. null for a build configured with another toolchain, or none.
function emscriptenOf(cache) {
  const m = /^(.*)[\\/]cmake[\\/]Modules[\\/]Platform[\\/]Emscripten\.cmake$/.exec(cache.get("CMAKE_TOOLCHAIN_FILE") ?? "");
  return m ? m[1] : null;
}

// Checks the toolchain components the documents list (clockwork:toolchain) against the Emscripten that made the
// build. The entry for the toolchain itself is held to emscripten-version.txt (a release's is "4.0.21", a build from the
// git tag's is 4.0.21-git). Each nested entry is held to the files its clockwork:toolchain_file names, read with its
// clockwork:toolchain_pattern.
function checkToolchain(writes, build) {
  const root = emscriptenOf(build.cache);
  const problems = [];
  for (const { proj, doc } of writes) {
    for (const c of doc.components.flatMap(withInner)) {
      if (prop(c, "toolchain") !== "emscripten") continue;
      const files = (prop(c, "toolchain_file") ?? "emscripten-version.txt").split(",").map((f) => f.trim()).filter(Boolean);
      const pattern = prop(c, "toolchain_pattern") ?? '^"?(\\d+\\.\\d+\\.\\d+)';
      for (const file of files) {
        const found = existsSync(join(root, file)) ? versionFrom(readFileSync(join(root, file), "utf8"), pattern) : null;
        if (found === null) problems.push(`${c.name}: ${pattern} matches nothing in ${file} of the build's Emscripten (${root})`);
        else if (found !== c.version) problems.push(`${c.name}: ${file} of the build's Emscripten (${root}) records ${found}, ${proj.name}'s list records ${c.version}`);
      }
    }
  }
  return problems;
}

// A hash of the C a sandbox module's build generated: every clockwork_module*.c and clockwork_module*.h in the
// module's folder, in name order, each name followed by the file's bytes.
function moduleHash(dir) {
  const names = existsSync(dir) ? readdirSync(dir).filter((n) => /^clockwork_module.*\.[ch]$/.test(n)).sort() : [];
  if (!names.length) throw new Error(`${dir} holds no clockwork_module*.c or clockwork_module*.h, so it is not a sandbox module's folder`);
  const hash = createHash("sha256");
  for (const n of names) hash.update(`${n}\0`).update(readFileSync(join(dir, n)));
  return hash.digest("hex");
}

// The sandbox module a native build links: CMake's CLOCKWORK_SANDBOX_DIR names its folder. `target module --build`
// has written the module's documents to <folder>/sbom, one for each project in the module's chain, each recording
// the hash of the module's C. Returns the folder, those documents, and a component that refers to the module's top
// document (the one no other document of the module refers to), added to clockwork's document for this build.
// Returns null for a build that links no module.
function linkedModule(writes, build) {
  const dir = build.cache.get("CLOCKWORK_SANDBOX_DIR");
  if (!dir) return null;
  const folder = join(dir, "sbom");
  const names = existsSync(folder) ? readdirSync(folder).filter((n) => n.endsWith("-module.cdx.json")).sort() : [];
  if (!names.length) throw new Error(`the build links the sandbox module in ${dir}, which has no documents (sbom/*-module.cdx.json): write them with \`target module <that folder>/sbom --build <the module's build directory>\``);
  const docs = names.map((name) => {
    const text = readFileSync(join(folder, name), "utf8");
    return { name, text, doc: JSON.parse(text) };
  });
  const sha = moduleHash(dir);
  for (const d of docs) {
    const recorded = prop(d.doc.metadata ?? {}, "module-sha256");
    if (recorded !== sha) throw new Error(`${join(folder, d.name)} records ${recorded ?? "no hash"} for the module's C, and the C in ${dir} hashes to ${sha}: the documents are from another build of the module`);
  }
  const link = (d) => `urn:cdx:${d.doc.serialNumber.replace(/^urn:uuid:/, "")}/${d.doc.version}`;
  const referred = new Set(docs.flatMap((d) => d.doc.components.flatMap(withInner)).flatMap((c) => c.externalReferences ?? [])
    .filter((r) => r.type === "bom").map((r) => r.url));
  const tops = docs.filter((d) => !referred.has(link(d)));
  if (tops.length !== 1) throw new Error(`${folder}: ${tops.length} documents that no other refers to (${tops.map((d) => d.name).join(", ") || "none"}); a module has one top document`);
  const own = writes.find((w) => w.proj.cargo);
  if (!own) throw new Error(`the build links the sandbox module in ${dir}, and no project in the chain is clockwork, whose library links it`);
  const subject = tops[0].doc.metadata.component;
  const component = {
    type: "library",
    "bom-ref": "clockwork-sandbox-module",
    name: "clockwork sandbox module",
    version: subject.version ?? "unversioned",
    description: `The engine compiled to WebAssembly by Emscripten and translated to C by wasm2c (CMake's CLOCKWORK_SANDBOX_DIR), built from ${subject.name}. ${tops[0].name} lists what it contains.`,
    ...(subject.licenses ? { licenses: subject.licenses } : {}),
    externalReferences: [{ type: "bom", url: link(tops[0]), comment: tops[0].name }],
    properties: [{ name: "clockwork:own", value: "yes" }, { name: "clockwork:module-sha256", value: sha }],
  };
  own.doc.components.push(component);
  own.doc.components.sort((a, b) => a.name.localeCompare(b.name) || a.version.localeCompare(b.version));
  return { dir, docs, component, proj: own.proj };
}

// Checks every file the build compiled, and every include directory it used, against the chain's lists. Each path
// is matched to the innermost of: a component's path or build-path (or the FetchContent directory of a fetched
// library), a project's vendor directory (vendored code with no entry), its build output directories, its own
// directories or root (its own code), or the build directory (files the configure generated). A file in a component
// the document for this target doesn't list means the options should have left it out but the build compiled it.
function checkBuild(writes, name, build, linked = null) {
  const buildDir = canonical(build.dir);
  const owners = [];
  const add = (dir, owner) => owners.push({ dir: canonical(dir), ...owner });
  // The linked sandbox module's folder holds the module's generated C. Added first, so it is the owner when a
  // list's entry names the same folder. An entry for a folder inside it (the wasm2c runtime) still owns that folder.
  if (linked) add(linked.dir, { kind: "component", proj: linked.proj, c: linked.component, listed: true });
  for (const { proj, doc } of writes) {
    const listed = new Set(doc.components.flatMap(withInner).map((c) => c["bom-ref"]));
    add(proj.root, { kind: "own", proj });
    for (const d of proj.ownDirs) add(join(proj.root, d), { kind: "own", proj });
    for (const d of proj.vendorDirs) add(join(proj.root, d), { kind: "vendor", proj, at: d });
    for (const d of SKIP) if (d !== ".git") add(join(proj.root, d), { kind: "output", proj, at: d });
    for (const c of proj.list.components.flatMap(withInner)) {
      const owner = { kind: "component", proj, c, listed: listed.has(c["bom-ref"]) };
      // build-path can list several directories (one build per architecture), comma-separated
      if (prop(c, "path")) add(join(proj.root, prop(c, "path")), owner);
      for (const d of (prop(c, "build-path") ?? "").split(",").map((s) => s.trim()).filter(Boolean)) add(join(proj.root, d), owner);
      if (prop(c, "fetch")) add(join(buildDir, "_deps", `${prop(c, "fetch").toLowerCase()}-src`), owner);
    }
  }
  add(buildDir, { kind: "generated" });
  // Innermost first. For the same directory a component wins over a vendor directory (SuperSonic's list has
  // sc3-plugins as one component covering a whole vendor directory).
  const rank = { component: 0, generated: 1, vendor: 2, output: 3, own: 4 };
  owners.sort((a, b) => b.dir.length - a.dir.length || rank[a.kind] - rank[b.kind]);
  const ownerOf = (p) => owners.find((o) => within(p, o.dir));
  // A path as shown in errors: relative to its project's root, or to the build directory.
  const show = (p, o) => (within(p, buildDir) ? relative(buildDir, p) : o?.proj ? relative(canonical(o.proj.root), p) : p);

  const problems = [];
  const files = new Set();
  const includes = new Set();
  const dbs = [join(build.dir, "compile_commands.json"), ...build.compiled];
  let entries = 0;
  for (const db of dbs) {
    if (!existsSync(db)) { problems.push(`${db}: no such compilation database (CMake writes one with -DCMAKE_EXPORT_COMPILE_COMMANDS=ON)`); continue; }
    for (const e of compiled(db)) {
      entries++;
      files.add(canonical(e.file));
      for (const i of e.includes) includes.add(canonical(i));
    }
  }
  if (!files.size) problems.push("the compilation databases name no file, so nothing was checked");

  const tally = new Map();
  for (const f of files) {
    const o = ownerOf(f);
    const label = !o ? "in no project" : o.kind === "own" ? `${o.proj.name}'s own code` : o.kind === "component" ? o.c.name
      : o.kind === "generated" ? "generated by the configure" : "unaccounted for";
    tally.set(label, (tally.get(label) ?? 0) + 1);
    if (!o) problems.push(`${f}: compiled, but in no project, component or own directory`);
    else if (o.kind === "vendor") problems.push(`${show(f, o)}: vendored code (under ${o.at}) that no entry of ${o.proj.name}'s list covers`);
    else if (o.kind === "output") problems.push(`${show(f, o)}: in ${o.proj.name}'s ${o.at}/, a build's output that no entry of its list covers`);
    else if (o.kind === "component" && !o.listed) problems.push(`${show(f, o)}: ${o.c.name}'s, which ${o.proj.name}'s document for ${name} does not list`);
  }
  let system = 0;
  for (const d of includes) {
    const o = ownerOf(d);
    if (!o) system++;
    // An include directory that is a vendor directory itself (-I src/vendor, for <oscpack/...>) is allowed: check()
    // already requires an entry for everything in it, and the files compiled from it are checked above. A header-only
    // library reached this way and left out of the document by the options is not caught; only the compiler's record
    // of which headers it read could show that.
    else if (o.kind === "vendor" && d === o.dir) continue;
    else if (o.kind === "vendor") problems.push(`${show(d, o)}: an include directory of vendored code (under ${o.at}) that no entry of ${o.proj.name}'s list covers`);
    else if (o.kind === "output") problems.push(`${show(d, o)}: an include directory in ${o.proj.name}'s ${o.at}/ that no entry of its list covers`);
    else if (o.kind === "component" && !o.listed) problems.push(`${show(d, o)}: an include directory of ${o.c.name}, which ${o.proj.name}'s document for ${name} does not list`);
  }
  // Each statement's clockwork:compiles_only rule: every file compiled from the statement's component must be one of
  // the rule's files. A file's directory is compared whole, and * in a rule's file name matches any run of characters.
  for (const { proj } of writes) {
    for (const s of ownStatements(proj)) {
      const rule = prop(s, "compiles_only");
      if (rule === undefined) continue;
      const allowed = rule.split(",").map((x) => x.trim()).filter(Boolean).map((file) => ({
        dir: canonical(join(proj.root, dirname(file))),
        name: nameMatcher(basename(file)),
      }));
      for (const { ref } of s.affects ?? []) {
        if (!owners.some((o) => o.kind === "component" && o.c["bom-ref"] === ref)) {
          problems.push(`${s.id}'s clockwork:compiles_only rule is for ${ref}, which no list has a directory for`);
          continue;
        }
        const from = [...files].filter((f) => { const o = ownerOf(f); return o?.kind === "component" && o.c["bom-ref"] === ref; });
        const others = from.filter((f) => !allowed.some((a) => dirname(f) === a.dir && a.name.test(basename(f))));
        for (const f of others) {
          const o = ownerOf(f);
          problems.push(`${show(f, o)}: compiled from ${o.c.name}, and ${s.id}'s clockwork:compiles_only rule lists only ${rule.trim() || "no file"}`);
        }
        if (others.length) continue;
        const record = { name: "clockwork:compiles_only", value: `${s.id} ${ref}: ${rule} (${from.length} compiled file${from.length === 1 ? "" : "s"})` };
        for (const { doc } of writes) {
          if (doc.components.flatMap(withInner).some((c) => c["bom-ref"] === ref)) doc.metadata.properties.push(record);
        }
      }
    }
  }
  const lines = [`sbom: ${name}: ${files.size} compiled files and ${includes.size} include directories (${system} the toolchain's or the system's), from ${entries} entries in ${dbs.length} compilation database(s):`];
  for (const [label, n] of [...tally].sort((a, b) => b[1] - a[1] || a[0].localeCompare(b[0]))) lines.push(`sbom:   ${String(n).padStart(5)}  ${label}`);
  return { lines, problems };
}

// ---------------------------------------------------------------------------
// Advisories
// ---------------------------------------------------------------------------

// The analysis states under which a VEX statement accepts an advisory.
const ACCEPTED = new Set(["not_affected", "false_positive", "resolved"]);

// How a component is looked up, or null when it cannot be.
export function lookup(c) {
  if (/^pkg:(cargo|npm)\//.test(c.purl ?? "")) return { kind: "purl", key: c.purl };
  const commit = prop(c, "upstream_commit");
  if (commit) return { kind: "commit", key: commit, fork: prop(c, "modified") === "yes" };
  // Our file adapted from an upstream file: look it up by the ancestor's upstream commit.
  const from = (c.pedigree?.ancestors ?? []).map((a) => prop(a, "upstream_commit")).find(Boolean);
  if (from) return { kind: "commit", key: from, fork: true };
  const search = prop(c, "advisory_search");
  if (search) return { kind: "search", key: search };
  // Our own code with no upstream: no advisory database lists it, so scan skips it. Tests, fuzzing and CodeQL cover
  // it, as they cover the rest of clockwork.
  if (isOwn(c)) return { kind: "own" };
  return null;
}

// fetch(), tried up to four times: again after a request that failed (no connection, a reset) and after a 429 or 5xx
// response, waiting 2, 4 and 8 seconds. Returns the last response. If the fourth request fails, throws an error that
// names the host. `fetch` and `wait` are parameters so the tests can stand in for the network and the clock.
export async function fetchRetrying(url, init, { fetch: request = fetch, wait = (ms) => new Promise((done) => setTimeout(done, ms)) } = {}) {
  const tries = 4;
  for (let n = 1; ; n++) {
    let res = null;
    let failure = null;
    try { res = await request(url, init); } catch (e) { failure = e; }
    if (res && res.status !== 429 && res.status < 500) return res;
    if (n === tries) {
      if (res) return res;
      throw new Error(`${new URL(url).host}: ${failure.message} (${tries} tries)`);
    }
    await wait(1000 * 2 ** n);
  }
}

// OSV, one request for every purl and commit: the advisory ids per query.
async function osvQuery(queries) {
  const res = await fetchRetrying("https://api.osv.dev/v1/querybatch", {
    method: "POST", headers: { "content-type": "application/json" }, body: JSON.stringify({ queries }),
  });
  if (!res.ok) throw new Error(`OSV: HTTP ${res.status}`);
  const { results } = await res.json();
  return results.map((r, i) => {
    if (r.next_page_token) throw new Error(`OSV: more than one page of advisories for ${JSON.stringify(queries[i])}`);
    return (r.vulns ?? []).map((v) => v.id);
  });
}

// OSV's record of one advisory, or null if it has none by that id.
async function osvRecord(id) {
  const res = await fetchRetrying(`https://api.osv.dev/v1/vulns/${encodeURIComponent(id)}`);
  if (res.status === 404) return null;
  if (!res.ok) throw new Error(`OSV: HTTP ${res.status} for ${id}`);
  return res.json();
}

// True if an OSV record says the advisory is open: not withdrawn, with at least one git range, and no git range that
// states where it ends.
export function openInOsv(record) {
  if (!record || record.withdrawn) return false;
  const ranges = (record.affected ?? []).flatMap((a) => a.ranges ?? []).filter((r) => r.type === "GIT");
  return ranges.length > 0 && !ranges.some((r) => (r.events ?? []).some((e) => e.fixed || e.last_affected || e.limit));
}

// The NVD's keyword search: the CVE ids that mention the words.
async function nvdSearch(keyword) {
  const res = await fetchRetrying(`https://services.nvd.nist.gov/rest/json/cves/2.0?keywordSearch=${encodeURIComponent(keyword)}`);
  if (!res.ok) throw new Error(`NVD: HTTP ${res.status}`);
  const body = await res.json();
  return (body.vulnerabilities ?? []).map((v) => v.cve.id);
}

// What a tag points at today, so a bumped GIT_TAG with a stale recorded
// commit is caught.
function tagCommit(url, tag) {
  const out = execFileSync("git", ["ls-remote", "--tags", url, `refs/tags/${tag}`, `refs/tags/${tag}^{}`], { encoding: "utf8" });
  const lines = out.trim().split("\n").filter(Boolean).map((l) => l.split("\t"));
  return (lines.find(([, ref]) => ref.endsWith("^{}")) ?? lines[0])?.[0];
}

// The VEX statements in a project's docs/vex.cdx.json.
function ownStatements(proj) {
  const file = join(proj.root, "docs", "vex.cdx.json");
  return existsSync(file) ? JSON.parse(readFileSync(file, "utf8")).vulnerabilities ?? [] : [];
}

// The project's VEX statements and those of every project it pins,
// recursively, each tree once: the pins' documents are scanned with its own.
export function readVex(proj = project(), seen = new Set()) {
  const key = realpathSync(proj.root);
  if (seen.has(key)) return { vulnerabilities: [] };
  seen.add(key);
  const pinned = proj.pins.flatMap((path) => readVex(project(join(proj.root, path)), seen).vulnerabilities);
  return { vulnerabilities: [...ownStatements(proj), ...pinned] };
}

// True for a calendar date written YYYY-MM-DD.
function isDate(text) {
  if (!/^\d{4}-\d{2}-\d{2}$/.test(text)) return false;
  const date = new Date(`${text}T00:00:00Z`);
  return !Number.isNaN(date.getTime()) && date.toISOString().slice(0, 10) === text;
}

// Scans the documents. Returns the report lines and the problems; the
// command exits non-zero on any problem. The lookups are parameters so the
// tests can stand in for the network. `today` is the date review dates are compared with, as YYYY-MM-DD (UTC).
export async function scan(files, { osv = osvQuery, record = osvRecord, nvd = nvdSearch, tag = tagCommit, vex = readVex(), root = ROOT,
                                    today = new Date().toISOString().slice(0, 10), unbuilt = false } = {}) {
  const problems = [];
  const lines = [];
  // Distinct components across the documents, by name and version.
  const components = new Map();
  // Each document's bom-refs and the clockwork:compiles_only checks its build recorded.
  const documents = [];
  for (const file of files) {
    const doc = JSON.parse(readFileSync(file, "utf8"));
    documents.push({
      name: relative(root, file),
      refs: new Set(doc.components.flatMap(withInner).map((c) => c["bom-ref"])),
      checked: (doc.metadata?.properties ?? []).filter((p) => p.name === "clockwork:compiles_only").map((p) => p.value),
    });
    for (const c of doc.components.flatMap(withInner)) {
      const key = `${c.name}@${c.version}`;
      if (!components.has(key)) components.set(key, { c, docs: [] });
      components.get(key).docs.push(relative(root, file));
    }
  }

  const entries = [...components.values()].sort((a, b) => a.c.name.localeCompare(b.c.name) || a.c.version.localeCompare(b.c.version));
  const queries = [];
  for (const e of entries) {
    e.how = lookup(e.c);
    if (!e.how) { problems.push(`${e.c.name} ${e.c.version}: no purl, clockwork:upstream_commit or clockwork:advisory_search; not looked up`); continue; }
    if (e.how.kind === "purl") { e.query = queries.length; queries.push({ package: { purl: e.how.key } }); }
    if (e.how.kind === "commit") { e.query = queries.length; queries.push({ commit: e.how.key }); }
  }
  const results = queries.length ? await osv(queries) : [];
  for (const e of entries) {
    if (!e.how) continue;
    e.ids = e.how.kind === "search" ? await nvd(e.how.key) : results[e.query];
    // A fetched library: the recorded commit must still be the tag.
    const fetched = prop(e.c, "fetch");
    if (fetched && e.how.kind === "commit") {
      const url = e.c.externalReferences?.find((r) => r.type === "vcs")?.url;
      const now = tag(url, e.c.version);
      if (now !== e.how.key) problems.push(`${e.c.name}: ${e.c.version} is ${now ?? "no tag"} at ${url}, the list records ${e.how.key}`);
    }
  }

  // The VEX statements: each accepts one advisory for one component.
  const statements = vex.vulnerabilities ?? [];
  const used = new Set();
  // Statements the lookups did not match, about a component looked up by commit, whose advisory OSV lists as open: OSV
  // may not have indexed the commit yet. They stay in use, so their review dates and rules are still checked below.
  const matched = (s) => entries.some((e) => e.ids?.includes(s.id) && s.affects?.some((a) => a.ref === e.c["bom-ref"]));
  for (const s of statements) {
    if (!ACCEPTED.has(s.analysis?.state) || matched(s)) continue;
    const about = entries.filter((e) => e.how?.kind === "commit" && s.affects?.some((a) => a.ref === e.c["bom-ref"]));
    if (!about.length || !openInOsv(await record(s.id))) continue;
    used.add(s);
    for (const e of about) (e.unmatched ??= new Set()).add(s.id);
  }
  let open = 0, accepted = 0;
  const width = Math.max(...entries.map((e) => `${e.c.name} ${e.c.version}`.length)) + 2;
  for (const e of entries) {
    if (e.how?.kind === "own") { lines.push(`${e.c.name} ${e.c.version}`.padEnd(width) + "own code, not looked up"); continue; }
    if (!e.ids) continue;
    const ref = e.c["bom-ref"];
    const verdicts = e.ids.map((id) => {
      // Two projects in a chain can each have a statement for the same advisory and component, each about that
      // project's builds. Both are in use, and the report shows the first.
      const matching = statements.filter((v) => v.id === id && v.affects?.some((a) => a.ref === ref) && ACCEPTED.has(v.analysis?.state));
      const s = matching[0];
      if (s) {
        for (const m of matching) used.add(m);
        accepted++;
        const basis = [prop(s, "compiles_only") !== undefined ? (unbuilt ? "rule to be checked against the build" : "rule checked against the build") : null,
                       prop(s, "review_by") !== undefined ? `review by ${prop(s, "review_by")}` : null].filter(Boolean);
        return `${id} (${[s.analysis.state, ...basis].join(", ")})`;
      }
      open++;
      return id;
    });
    const how = e.how.kind === "purl" ? "purl"
      : e.how.kind === "commit" ? `${e.how.fork ? "fork of" : "commit"} ${e.how.key.slice(0, 7)}`
      : `NVD "${e.how.key}"`;
    lines.push(`${e.c.name} ${e.c.version}`.padEnd(width) + how.padEnd(22) + `${e.ids.length}${verdicts.length ? ": " + verdicts.join(", ") : ""}${e.unmatched ? " (this commit may not be indexed yet)" : ""}`);
  }
  for (const e of entries.filter((e) => e.unmatched)) {
    lines.push(`sbom: ${e.c.name}: OSV lists ${[...e.unmatched].join(", ")} as open, and did not match ${e.unmatched.size > 1 ? "them" : "it"} to commit ${e.how.key.slice(0, 7)}. It may not have indexed that commit yet; until it has, this scan can miss new advisories for ${e.c.name}`);
  }
  // A statement in use needs a review date that has not passed, a rule that the build of every
  // document listing the component was checked against, or both.
  for (const s of used) {
    const refs = s.affects.map((a) => a.ref);
    const about = `docs/vex.cdx.json: ${s.id} for ${refs.join(", ")}`;
    const by = prop(s, "review_by");
    const rule = prop(s, "compiles_only");
    if (by === undefined && rule === undefined) problems.push(`${about} has neither a clockwork:review_by date nor a clockwork:compiles_only rule`);
    if (by !== undefined && !isDate(by)) problems.push(`${about}: clockwork:review_by is "${by}", not a date written YYYY-MM-DD`);
    else if (by !== undefined && by < today) problems.push(`${about}: the review was due by ${by}`);
    // Documents written before there is a build record no check: the scan of the build's own documents asks for it.
    if (rule === undefined || unbuilt) continue;
    for (const ref of refs) {
      for (const d of documents) {
        if (d.refs.has(ref) && !d.checked.some((value) => value.startsWith(`${s.id} ${ref}: ${rule} (`))) {
          problems.push(`${d.name}: lists ${ref}, and records no check of ${s.id}'s clockwork:compiles_only rule (${rule}); a document written with --build records it`);
        }
      }
    }
  }
  // A statement about a scanned component that is not in use is stale.
  const scanned = new Set(entries.map((e) => e.c["bom-ref"]));
  for (const s of statements) {
    if (!used.has(s) && s.affects?.some((a) => scanned.has(a.ref))) {
      problems.push(`docs/vex.cdx.json: ${s.id} for ${s.affects.map((a) => a.ref).join(", ")} matches no advisory the scan found; stale`);
    }
  }
  const kinds = { purl: 0, commit: 0, search: 0, own: 0 };
  for (const e of entries) if (e.how) kinds[e.how.kind]++;
  lines.push(`sbom: ${files.length} document(s), ${entries.length} distinct components, ${kinds.purl} looked up by purl, ${kinds.commit} by upstream commit, ${kinds.search} by NVD search${kinds.own ? `, ${kinds.own} own code not looked up` : ""}: ${open + accepted} advisories, ${accepted} accepted by docs/vex.cdx.json, ${open} open`);
  if (open) problems.push(`${open} open advisories`);
  return { lines, problems };
}

async function main() {
  const argv = process.argv.slice(2);
  const at = argv.indexOf("--root");
  const proj = project(at >= 0 ? resolve(argv[at + 1]) : ROOT);
  if (at >= 0) argv.splice(at, 2);
  // `--option NAME=ON|OFF`, repeatable, and `--variant <label>`: a build with
  // other options than the defaults, written as its own document.
  const overrides = [];
  let variant = "";
  for (let i = argv.indexOf("--option"); i >= 0; i = argv.indexOf("--option")) {
    const m = /^([A-Z0-9_]+)=(ON|OFF)$/.exec(argv[i + 1] ?? "");
    if (!m) throw new Error(`--option takes NAME=ON or NAME=OFF, not "${argv[i + 1] ?? ""}"`);
    overrides.push([m[1], m[2] === "ON"]);
    argv.splice(i, 2);
  }
  const vi = argv.indexOf("--variant");
  if (vi >= 0) {
    variant = argv[vi + 1] ?? "";
    if (!/^[a-z0-9-]+$/.test(variant)) throw new Error("--variant takes a label of lower-case letters, digits and dashes");
    argv.splice(vi, 2);
  }
  // --build <dir> and --compiled <file> (repeatable): write the documents of one build, checked against what it compiled.
  const take = (flag) => {
    const i = argv.indexOf(flag);
    if (i < 0) return null;
    const v = argv[i + 1];
    if (!v) throw new Error(`${flag} takes a path`);
    argv.splice(i, 2);
    return resolve(v);
  };
  // --notices: each component of the documents also carries its licence files and copyright lines.
  const nt = argv.indexOf("--notices");
  if (nt >= 0) argv.splice(nt, 1);
  const dir = take("--build");
  const compiledDbs = [];
  for (let f = take("--compiled"); f; f = take("--compiled")) compiledDbs.push(f);
  if (dir && overrides.length) throw new Error("--build takes the options from the build's CMakeCache.txt; --option is for a document of options without a build");
  if (compiledDbs.length && !dir) throw new Error("--compiled goes with --build");
  if (overrides.length && !variant) throw new Error("--option needs --variant: a build with other options is a different document");
  let cache = null;
  if (dir) {
    if (!existsSync(join(dir, "CMakeCache.txt"))) throw new Error(`${dir}: no CMakeCache.txt, so not a directory CMake configured`);
    cache = readCache(join(dir, "CMakeCache.txt"));
  }
  const build = { overrides, variant, dir, cache, compiled: compiledDbs, notices: nt >= 0 };
  const [cmd, ...args] = argv;
  if (cmd === "check") check(proj);
  else if (cmd === "target" && args.length >= 1) {
    if (dir && args[0] === "all") throw new Error("--build names one target's build: give that target, not all");
    writeTargets(proj, args[0], args[1] ? resolve(args[1]) : join(proj.root, "build", "sbom"), args[2], build);
  } else if (cmd === "scan" && args.filter((a) => a !== "--unbuilt").length >= 1) {
    const { lines, problems } = await scan(args.filter((a) => a !== "--unbuilt").map((a) => resolve(a)),
                                           { vex: readVex(proj), root: proj.root, unbuilt: args.includes("--unbuilt") });
    for (const l of lines) console.log(l);
    for (const p of problems) console.error(`sbom: ${p}`);
    process.exit(problems.length ? 1 : 0);
  } else {
    console.error("usage: sbom.mjs [--root <dir>] check | target <name>|all [outdir] [version] [--option NAME=ON|OFF]... [--variant <label>] [--notices]"
      + " | target <name> [outdir] [version] --build <dir> [--compiled <file>]... [--notices] | scan [--unbuilt] <document>...");
    process.exit(2);
  }
}

// Run main() when node was started with this file, and not when another module imports it. Node resolves symbolic
// links in import.meta.url and leaves them in process.argv[1], so both are resolved before they are compared.
if (process.argv[1] && existsSync(process.argv[1]) && canonical(process.argv[1]) === canonical(fileURLToPath(import.meta.url))) {
  try {
    await main();
  } catch (e) {
    console.error(`sbom: ${e.message}`);
    process.exit(1);
  }
}
