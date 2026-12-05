// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-Clockwork-Commercial
// Copyright (c) 2026 Sam Aaron
//
// scripts/sbom.mjs: the hand-kept component list passes its own check, and
// the per-target documents say what each default build of clockwork actually
// contains: the crates cargo resolves for that platform, the web client's
// npm packages, and the vendored code the target's default options compile
// in, each with a version and a licence, and nothing that build does not
// ship (Catch2, Link, the NIF headers, the ASIO SDK are off by default).
import { test } from "node:test";
import assert from "node:assert/strict";
import { execFileSync } from "node:child_process";
import { existsSync, mkdirSync, mkdtempSync, readFileSync, readdirSync, rmSync, symlinkSync, writeFileSync } from "node:fs";
import { tmpdir } from "node:os";
import { basename, dirname, join } from "node:path";
import { fileURLToPath } from "node:url";

const root = join(dirname(fileURLToPath(import.meta.url)), "..");
const script = join(root, "scripts", "sbom.mjs");
const TARGETS = ["linux-x64", "linux-arm64", "linux-x86", "macos-arm64", "macos-x64", "windows-x64", "web"];

const out = mkdtempSync(join(tmpdir(), "clockwork-sbom-"));
process.on("exit", () => rmSync(out, { recursive: true, force: true }));

test("the component list passes its own check", () => {
  const text = execFileSync("node", [script, "check"], { encoding: "utf8" });
  assert.match(text, /every vendored path and fetch accounted for/);
});

const docs = {};
test("every target writes a CycloneDX document", () => {
  execFileSync("node", [script, "target", "all", out, "test"], { encoding: "utf8", cwd: root });
  for (const t of TARGETS) {
    const d = JSON.parse(readFileSync(join(out, `clockwork-${t}.cdx.json`), "utf8"));
    assert.equal(d.bomFormat, "CycloneDX");
    assert.equal(d.specVersion, "1.6");
    assert.equal(d.metadata.component.name, "clockwork");
    assert.equal(d.metadata.component.version, "test");
    assert.equal(d.metadata.properties.find((p) => p.name === "clockwork:target").value, t);
    docs[t] = d;
  }
});

const names = (t) => new Set(docs[t].components.map((c) => c.name.split(" ")[0]));
// All components of a document, nested ones included (Smoothie contains the JUCE modules).
const all = (cs) => cs.flatMap((c) => [c, ...all(c.components ?? [])]);

test("every component has a version and a licence, and one entry per name and version", () => {
  for (const t of TARGETS) {
    const seen = new Set();
    for (const c of all(docs[t].components)) {
      assert.ok(c.version, `${t}: ${c.name} has no version`);
      assert.ok(c.licenses?.length, `${t}: ${c.name} has no licence`);
      const key = `${c.name}@${c.version}`;
      assert.ok(!seen.has(key), `${t}: ${key} listed twice`);
      seen.add(key);
    }
  }
});

test("clockwork's own crates are the subject, not components", () => {
  for (const t of TARGETS) {
    for (const c of docs[t].components) assert.ok(!c.name.startsWith("clockwork-"), `${t}: ${c.name}`);
  }
});

test("the vendored code a default build compiles in, and only that", () => {
  for (const t of TARGETS) {
    const n = names(t);
    assert.ok(n.has("oscpack"), `${t}: oscpack`);
    // Off by default, or never shipped.
    for (const off of ["Catch2", "Ableton", "Erlang/OTP", "Steinberg", "libsamplerate"]) assert.ok(!n.has(off), `${t} lists ${off}`);
  }
  for (const t of TARGETS.filter((t) => t !== "web")) {
    const n = names(t);
    for (const native of ["Smoothie", "midir", "CLAP", "VST"]) assert.ok(n.has(native), `${t}: ${native}`);
  }
  const web = names("web");
  for (const notWeb of ["Smoothie", "midir", "CLAP", "VST"]) assert.ok(!web.has(notWeb), `web lists ${notWeb}`);
});

test("Smoothie is our own component, with JUCE 7.0.12 nested inside it", () => {
  for (const t of TARGETS.filter((t) => t !== "web")) {
    const s = docs[t].components.find((c) => c.name === "Smoothie");
    assert.ok(s, `${t}: Smoothie`);
    assert.equal(s.author, "Sam Aaron");
    assert.equal(s.licenses[0].expression, "ISC");
    assert.equal(s.version, "test", "own code gets the document's version");
    const juce = s.components?.find((c) => c.name === "JUCE");
    assert.ok(juce, `${t}: JUCE nested in Smoothie`);
    assert.equal(juce.version, "7.0.12");
    assert.equal(juce.author, "Raw Material Software");
    assert.ok(!docs[t].components.some((c) => c.name.startsWith("JUCE")), `${t}: JUCE is nested in Smoothie, not top-level`);
  }
});

test("the crates follow the platform", () => {
  assert.ok(names("linux-x64").has("alsa"), "linux: alsa");
  assert.ok(names("linux-x64").has("gilrs"), "linux: gilrs");
  assert.ok(!names("macos-arm64").has("gilrs"), "macOS uses the GameController framework, not gilrs");
  assert.ok(names("macos-arm64").has("coremidi"), "macOS: coremidi");
  assert.ok(names("windows-x64").has("windows-sys"), "windows: windows-sys");
  assert.ok(!names("windows-x64").has("gilrs") && !names("windows-x64").has("rusty-xinput"),
    "Windows reads XInput directly, through windows-sys: neither gilrs nor its xinput crate");
  assert.ok(!names("linux-x64").has("windows-sys"), "linux without windows-sys");
  assert.ok(names("web").has("wasm-bindgen"), "web: wasm-bindgen");
  assert.ok(!names("web").has("alsa") && !names("web").has("coremidi"), "web without a native MIDI backend");
});

test("the web client's runtime npm packages, and no dev dependency", () => {
  const web = docs.web.components.filter((c) => c.purl?.startsWith("pkg:npm/"));
  assert.ok(web.some((c) => c.name === "@thi.ng/malloc"), "@thi.ng/malloc");
  assert.ok(web.every((c) => c.name !== "esbuild" && c.name !== "@playwright/test"), "no dev dependency");
  assert.ok(web.every((c) => c.purl.startsWith("pkg:npm/%40thi.ng/")), "purls name the scope");
  for (const t of TARGETS.filter((t) => t !== "web")) {
    assert.ok(!docs[t].components.some((c) => c.purl?.startsWith("pkg:npm/")), `${t} has no npm packages`);
  }
});

// The scan, with the network stood in for: every component of every document
// is looked up one way or another, nothing vendored is skipped, an advisory
// fails the scan unless a VEX statement accepts it, a stale statement fails
// it, and a fetched library's recorded commit must still be its tag.
const { fetchRetrying, lookup, scan } = await import(script);
const files = TARGETS.map((t) => join(out, `clockwork-${t}.cdx.json`));
const canary = join(root, "test", "fixtures", "sbom-canary.cdx.json");
const quiet = { osv: async (qs) => qs.map(() => []), nvd: async () => [], tag: () => undefined, vex: { vulnerabilities: [] } };
// Answers as the list records them, so the tag check passes.
const list = JSON.parse(readFileSync(join(root, "docs", "components.cdx.json"), "utf8"));
const recorded = (url, tag) => list.components.find((c) => c.version === tag && c.externalReferences?.some((r) => r.url === url))
  ?.properties.find((p) => p.name === "clockwork:upstream_commit")?.value;

test("lookup() handles every component: vendored code by its upstream commit, own code as 'own'", () => {
  for (const t of TARGETS) {
    for (const c of all(docs[t].components)) {
      const how = lookup(c);
      assert.ok(how, `${t}: ${c.name} ${c.version} cannot be looked up`);
      if (how.kind === "own") {
        assert.equal(c.author, "Sam Aaron", `${t}: lookup() returned 'own' for ${c.name}, so its author must be Sam Aaron`);
        continue;
      }
      if (!c.purl?.startsWith("pkg:cargo/") && !c.purl?.startsWith("pkg:npm/")) {
        // dlmalloc has no public repository: the NVD is searched for its name
        if (c.name === "dlmalloc") { assert.deepEqual(how, { kind: "search", key: "dlmalloc" }); continue; }
        assert.equal(how.kind, "commit", `${t}: ${c.name} is vendored and must be looked up by commit`);
        assert.match(how.key, /^[0-9a-f]{40}$/);
      }
    }
  }
  assert.equal(lookup(JSON.parse(readFileSync(canary, "utf8")).components[2]).kind, "search", "a keyword search when there is no repository");
  assert.equal(lookup({ name: "x", version: "1" }), null);
});

test("LinkAudioInputRenderer is our own component, with Link's example file as its pedigree ancestor", () => {
  execFileSync("node", [script, "target", "macos-arm64", out, "test", "--option", "CLOCKWORK_LINK=ON", "--option", "CLOCKWORK_LINK_AUDIO=ON", "--variant", "link-audio"],
               { encoding: "utf8", cwd: root });
  const doc = JSON.parse(readFileSync(join(out, "clockwork-macos-arm64-link-audio.cdx.json"), "utf8"));
  const r = doc.components.find((c) => c["bom-ref"] === "link-audio-renderer");
  assert.ok(r, "listed when CLOCKWORK_LINK_AUDIO=ON");
  assert.equal(r.name, "LinkAudioInputRenderer");
  assert.equal(r.author, "Sam Aaron");
  assert.equal(r.version, "test", "own code gets the document's version");
  assert.equal(r.licenses[0].expression, "GPL-2.0-or-later", "derived from GPL code, so GPL-2.0-or-later");
  const [a] = r.pedigree.ancestors;
  assert.equal(a.author, "Ableton AG");
  assert.equal(a.version, "Link-4.1.1");
  assert.deepEqual(lookup(r), { kind: "commit", key: "5ba907ae027a8c2ec8824463e37296dcefc5e9be", fork: true });
});

test("a clean scan: every component queried, forks said to be forks, no open advisory", async () => {
  const queried = [];
  const searched = [];
  const { lines, problems } = await scan(files, { ...quiet, osv: async (qs) => { queried.push(...qs); return qs.map(() => []); },
                                                  nvd: async (keyword) => { searched.push(keyword); return []; }, tag: recorded });
  assert.deepEqual(problems, []);
  const distinct = new Set(TARGETS.flatMap((t) => all(docs[t].components).filter((c) => ["purl", "commit"].includes(lookup(c).kind)).map((c) => `${c.name}@${c.version}`)));
  assert.equal(queried.length, distinct.size, "one OSV query per distinct component looked up by purl or commit, none for own code");
  assert.deepEqual(searched, ["dlmalloc"], "the NVD is searched once, for dlmalloc, which the web target's document lists");
  assert.ok(queried.some((q) => q.commit === "4f43011b96eb0636104cb3e433894cda98243626"), "JUCE is queried by commit 4f43011");
  assert.ok(lines.some((l) => l.startsWith("JUCE 7.0.12") && l.includes("fork of 4f43011")), "the report shows JUCE as a fork of 4f43011");
  assert.ok(lines.some((l) => l.startsWith("Smoothie") && l.includes("own code, not looked up")), "the report shows Smoothie as own code, not looked up");
  assert.ok(lines.some((l) => l.startsWith("CLAP") && l.includes("commit 195b42a")), "an unmodified copy is reported by its commit");
  assert.match(lines.at(-1), /0 advisories, 0 accepted by docs\/vex.cdx.json, 0 open/);
});

test("an advisory fails the scan, and a VEX statement for that component accepts it", async () => {
  const osv = async (qs) => qs.map((q) => (q.commit === "77ef129cf58123a4fe9cf0f8f928fbd9515478b7" ? ["OSV-2020-1372"] : []));
  const open = await scan(files, { ...quiet, osv, tag: recorded });
  assert.deepEqual(open.problems, ["1 open advisories"]);
  assert.ok(open.lines.some((l) => l.startsWith("oscpack 1.1.0") && l.endsWith("1: OSV-2020-1372")));

  const statement = { id: "OSV-2020-1372", affects: [{ ref: "oscpack" }], analysis: { state: "not_affected", justification: "code_not_present" },
                      properties: [{ name: "clockwork:review_by", value: "2027-06-01" }] };
  const accepted = await scan(files, { ...quiet, osv, tag: recorded, today: "2026-12-05", vex: { vulnerabilities: [statement] } });
  assert.deepEqual(accepted.problems, []);
  assert.ok(accepted.lines.some((l) => l.startsWith("oscpack 1.1.0") && l.endsWith("1: OSV-2020-1372 (not_affected, review by 2027-06-01)")));

  // A statement for another component, or one under investigation, accepts nothing.
  for (const wrong of [{ ...statement, affects: [{ ref: "clap" }] }, { ...statement, analysis: { state: "in_triage" } }]) {
    const r = await scan(files, { ...quiet, osv, tag: recorded, vex: { vulnerabilities: [wrong] } });
    assert.ok(r.problems.includes("1 open advisories"), JSON.stringify(wrong));
  }
});

test("a VEX statement that matches nothing is stale and fails the scan", async () => {
  const stale = { id: "CVE-2000-0001", affects: [{ ref: "oscpack" }], analysis: { state: "resolved" } };
  const { problems } = await scan(files, { ...quiet, tag: recorded, vex: { vulnerabilities: [stale] } });
  assert.equal(problems.length, 1);
  assert.match(problems[0], /CVE-2000-0001 for oscpack matches no advisory the scan found; stale/);
});

// A property of a statement in docs/vex.cdx.json.
const vexProp = (n, value) => ({ name: `clockwork:${n}`, value });

test("a statement accepts an advisory only with a review date that has not passed", async () => {
  const osv = async (qs) => qs.map((q) => (q.commit === "77ef129cf58123a4fe9cf0f8f928fbd9515478b7" ? ["OSV-2020-1372"] : []));
  const run = (...properties) => scan(files, { ...quiet, osv, tag: recorded, today: "2026-12-05", vex: { vulnerabilities: [
    { id: "OSV-2020-1372", affects: [{ ref: "oscpack" }], analysis: { state: "not_affected", justification: "code_not_present" }, properties }] } });

  const neither = await run();
  assert.deepEqual(neither.problems, ["docs/vex.cdx.json: OSV-2020-1372 for oscpack has neither a clockwork:review_by date nor a clockwork:compiles_only rule"]);

  // the review is due by the end of the date
  for (const date of ["2026-12-05", "2027-06-01"]) {
    const r = await run(vexProp("review_by", date));
    assert.deepEqual(r.problems, [], date);
    assert.ok(r.lines.some((l) => l.startsWith("oscpack 1.1.0") && l.endsWith(`1: OSV-2020-1372 (not_affected, review by ${date})`)), date);
  }
  const due = await run(vexProp("review_by", "2026-12-04"));
  assert.deepEqual(due.problems, ["docs/vex.cdx.json: OSV-2020-1372 for oscpack: the review was due by 2026-12-04"]);
  for (const bad of ["soon", "2027-6-1", "2027-13-01", "2027-02-30", ""]) {
    const r = await run(vexProp("review_by", bad));
    assert.deepEqual(r.problems, [`docs/vex.cdx.json: OSV-2020-1372 for oscpack: clockwork:review_by is "${bad}", not a date written YYYY-MM-DD`], bad);
  }
});

test("a statement with a clockwork:compiles_only rule accepts an advisory only in documents that record the rule's check", async () => {
  const dir = mkdtempSync(join(tmpdir(), "clockwork-sbom-rule-"));
  process.on("exit", () => rmSync(dir, { recursive: true, force: true }));
  const component = { "bom-ref": "third", name: "third", version: "1.0", properties: [vexProp("upstream_commit", "7654321" + "0".repeat(33))] };
  const doc = (name, properties) => {
    const file = join(dir, name);
    writeFileSync(file, JSON.stringify({ bomFormat: "CycloneDX", metadata: { properties }, components: [component] }));
    return file;
  };
  const rule = "third/a.c, third/b.c";
  const statement = (...more) => ({ id: "CVE-2000-0002", affects: [{ ref: "third" }], analysis: { state: "not_affected", justification: "code_not_present" },
                                    properties: [vexProp("compiles_only", rule), ...more] });
  const run = (docs, s = statement()) => scan(docs, { ...quiet, osv: async (qs) => qs.map(() => ["CVE-2000-0002"]), today: "2026-12-05", vex: { vulnerabilities: [s] }, root: dir });

  const checked = doc("checked.cdx.json", [vexProp("target", "macos-arm64"), vexProp("compiles_only", `CVE-2000-0002 third: ${rule} (2 compiled files)`)]);
  const ok = await run([checked]);
  assert.deepEqual(ok.problems, []);
  assert.ok(ok.lines.some((l) => l.startsWith("third 1.0") && l.endsWith("1: CVE-2000-0002 (not_affected, rule checked against the build)")), ok.lines.join("\n"));

  // a document written without --build, and one whose build was checked against another rule
  const unchecked = doc("unchecked.cdx.json", [vexProp("target", "macos-arm64")]);
  const other = doc("other-rule.cdx.json", [vexProp("compiles_only", "CVE-2000-0002 third: third/a.c (1 compiled file)")]);
  for (const d of [unchecked, other]) {
    const r = await run([checked, d]);
    assert.deepEqual(r.problems, [`${basename(d)}: lists third, and records no check of CVE-2000-0002's clockwork:compiles_only rule (${rule}); a document written with --build records it`]);
  }

  // a statement with a rule and a date is held to both
  assert.deepEqual((await run([checked], statement(vexProp("review_by", "2027-06-01")))).problems, []);
  assert.deepEqual((await run([checked], statement(vexProp("review_by", "2026-12-04")))).problems, ["docs/vex.cdx.json: CVE-2000-0002 for third: the review was due by 2026-12-04"]);
  assert.equal((await run([unchecked], statement(vexProp("review_by", "2027-06-01")))).problems.length, 1);
});

test("two statements for one advisory and component are both in use, and each needs a date or a rule", async () => {
  const osv = async (qs) => qs.map((q) => (q.commit === "77ef129cf58123a4fe9cf0f8f928fbd9515478b7" ? ["OSV-2020-1372"] : []));
  const statement = (...properties) => ({ id: "OSV-2020-1372", affects: [{ ref: "oscpack" }], analysis: { state: "not_affected" }, properties });
  const run = (...statements) => scan(files, { ...quiet, osv, tag: recorded, today: "2026-12-05", vex: { vulnerabilities: statements } });
  assert.deepEqual((await run(statement(vexProp("review_by", "2027-06-01")), statement(vexProp("review_by", "2027-01-01")))).problems, []);
  assert.deepEqual((await run(statement(vexProp("review_by", "2027-06-01")), statement())).problems,
                   ["docs/vex.cdx.json: OSV-2020-1372 for oscpack has neither a clockwork:review_by date nor a clockwork:compiles_only rule"]);
});

test("a lookup is tried again after a failed request or a 429 or 5xx response, four times at most", async () => {
  const waits = [];
  const wait = async (ms) => { waits.push(ms); };
  // a fetch that gives each answer in turn, then repeats the last one
  const answers = (...list) => {
    const f = async () => {
      const a = list[Math.min(f.calls++, list.length - 1)];
      if (a instanceof Error) throw a;
      return a;
    };
    f.calls = 0;
    return f;
  };
  const res = (status) => ({ ok: status >= 200 && status < 300, status });
  const down = new TypeError("fetch failed");

  let f = answers(down, res(503), res(429), res(200));
  assert.equal((await fetchRetrying("https://api.osv.dev/v1/querybatch", {}, { fetch: f, wait })).status, 200);
  assert.equal(f.calls, 4);
  assert.deepEqual(waits, [2000, 4000, 8000]);

  // a response that another try would not change is returned at once
  f = answers(res(404));
  assert.equal((await fetchRetrying("https://api.osv.dev/v1/querybatch", {}, { fetch: f, wait })).status, 404);
  assert.equal(f.calls, 1);

  // the fourth failure is the result
  f = answers(res(503));
  assert.equal((await fetchRetrying("https://api.osv.dev/v1/querybatch", {}, { fetch: f, wait })).status, 503);
  assert.equal(f.calls, 4);
  f = answers(down);
  await assert.rejects(fetchRetrying("https://api.osv.dev/v1/querybatch", {}, { fetch: f, wait }), /api\.osv\.dev: fetch failed \(4 tries\)/);
  assert.equal(f.calls, 4);
});

test("the script runs when node starts it through a symbolic link", () => {
  const dir = mkdtempSync(join(tmpdir(), "clockwork-sbom-link-"));
  process.on("exit", () => rmSync(dir, { recursive: true, force: true }));
  symlinkSync(root, join(dir, "clockwork"));
  const text = execFileSync("node", [join(dir, "clockwork", "scripts", "sbom.mjs"), "check"], { encoding: "utf8", stdio: "pipe" });
  assert.match(text, /every vendored path and fetch accounted for/);
});

test("a fetched library whose tag no longer points at the recorded commit fails the scan", async () => {
  const moved = (url, tag) => (tag === "1.2.10" ? "0000000000000000000000000000000000000000" : recorded(url, tag));
  const { problems } = await scan(files, { ...quiet, tag: moved });
  assert.equal(problems.length, 1);
  assert.match(problems[0], /CLAP: 1\.2\.10 is 0{40} at .* the list records 195b42a/);
});

test("a component that cannot be looked up fails the scan rather than being skipped", async () => {
  const file = join(out, "unsourced.cdx.json");
  writeFileSync(file, JSON.stringify({ bomFormat: "CycloneDX", components: [{ "bom-ref": "x", name: "mystery", version: "1.0", properties: [{ name: "clockwork:modified", value: "no" }] }] }));
  const { problems } = await scan([file], quiet);
  assert.deepEqual(problems, ["mystery 1.0: no purl, clockwork:upstream_commit or clockwork:advisory_search; not looked up"]);
});

test("the canary fixture is looked up each of the three ways and fails on what it finds", async () => {
  const osv = async (qs) => qs.map((q) => (q.commit ? ["CVE-2022-37434"] : ["GHSA-p6mc-m468-83gw"]));
  const nvd = async (keyword) => (keyword === "zlib inflate" ? ["CVE-2022-37434"] : []);
  const { lines, problems } = await scan([canary], { ...quiet, osv, nvd });
  assert.deepEqual(problems, ["3 open advisories"]);
  assert.match(lines.at(-1), /1 looked up by purl, 1 by upstream commit, 1 by NVD search: 3 advisories/);
});

// A project that pins clockwork (SuperSonic's shape): its own list and
// settings, a fork that carries another project's code inside it, and
// clockwork at the pin. Run with --root.
const { project, readVex } = await import(script);
const fork = "abcdef1" + "0".repeat(33);
const lib = "1234567" + "0".repeat(33);
function fixtureProject(edit = (l) => l, dir = mkdtempSync(join(tmpdir(), "clockwork-sbom-project-"))) {
  process.on("exit", () => rmSync(dir, { recursive: true, force: true }));
  mkdirSync(join(dir, "docs"), { recursive: true });
  mkdirSync(join(dir, "fork", "vendor", "lib"), { recursive: true });
  writeFileSync(join(dir, "fork", "VERSION.h"), '#define FORK_COMMIT "abcdef1"\n#define V_MAJOR 1\n#define V_MINOR 2\n#define V_TWEAK "-dev"\n');
  writeFileSync(join(dir, "CMakeLists.txt"), 'option(PRJ_THING "a thing" ON)\n');
  symlinkSync(root, join(dir, "clockwork"));
  const p = (name, value) => ({ name: `clockwork:${name}`, value });
  const l = {
    bomFormat: "CycloneDX", specVersion: "1.6", version: 1,
    metadata: {
      component: { type: "library", "bom-ref": "fixture", name: "fixture" },
      properties: [p("vendor-dirs", "fork/vendor"), p("option-prefix", "PRJ_"), p("pins", "clockwork")],
    },
    components: [
      { type: "library", "bom-ref": "fork", name: "fork", version: "1.2-dev", properties: [
        p("path", "fork"), p("targets", "native,web"), p("version_file", "fork/VERSION.h"),
        p("version_pattern", 'V_MAJOR (\\d+)[\\s\\S]*?V_MINOR (\\d+)[\\s\\S]*?V_TWEAK "([^"]*)"'),
        p("upstream_commit", fork), p("commit_file", "fork/VERSION.h"), p("commit_pattern", 'FORK_COMMIT "([0-9a-f]+)"'), p("modified", "yes")] },
      { type: "library", "bom-ref": "lib", name: "lib", version: "1234567", properties: [
        p("path", "fork/vendor/lib"), p("targets", "native,web"), p("version_from", "upstream_commit"), p("upstream_commit", lib)] },
    ],
  };
  writeFileSync(join(dir, "docs", "components.cdx.json"), JSON.stringify(edit(l), null, 2));
  return dir;
}
const checkProject = (dir) => {
  try {
    return { ok: true, text: execFileSync("node", [script, "--root", dir, "check"], { encoding: "utf8", stdio: "pipe" }) };
  } catch (e) {
    return { ok: false, text: e.stderr.toString() };
  }
};
const prop = (c, n) => c.properties?.find((x) => x.name === `clockwork:${n}`)?.value;

test("a project that pins clockwork passes its check and refers to clockwork's document for each target", () => {
  const dir = fixtureProject();
  assert.ok(checkProject(dir).ok);
  const outdir = join(dir, "sbom");
  execFileSync("node", [script, "--root", dir, "target", "web", outdir, "v1"], { encoding: "utf8" });
  const own = JSON.parse(readFileSync(join(outdir, "fixture-web.cdx.json"), "utf8"));
  const cw = JSON.parse(readFileSync(join(outdir, "clockwork-web.cdx.json"), "utf8"));
  const head = execFileSync("git", ["-C", root, "rev-parse", "HEAD"], { encoding: "utf8" }).trim();
  assert.equal(cw.metadata.component.version, head.slice(0, 7));
  const pinned = own.components.find((c) => c.name === "clockwork");
  assert.equal(pinned.version, head.slice(0, 7));
  assert.equal(prop(pinned, "upstream_commit"), head);
  const link = pinned.externalReferences.find((r) => r.type === "bom");
  assert.equal(link.url, `urn:cdx:${cw.serialNumber.replace(/^urn:uuid:/, "")}/1`);
  assert.deepEqual(own.components.map((c) => c.name).sort(), ["clockwork", "fork", "lib"]);
});

test("a fork's version is read with its pre-release suffix, and its upstream commit is held to the one its source records", () => {
  const v = checkProject(fixtureProject((l) => { l.components[0].version = "1.2"; return l; }));
  assert.ok(!v.ok);
  assert.match(v.text, /fork: fork\/VERSION.h says 1.2-dev, the list says 1.2/);
  const r = checkProject(fixtureProject((l) => {
    l.components[0].properties.find((x) => x.name === "clockwork:upstream_commit").value = "f".repeat(40);
    return l;
  }));
  assert.ok(!r.ok);
  assert.match(r.text, /fork: fork\/VERSION.h records upstream commit abcdef1, the list records f{40}/);
});

test("code with no release versions is versioned by the first seven characters of its upstream commit", () => {
  const r = checkProject(fixtureProject((l) => { l.components[1].version = "7654321"; return l; }));
  assert.ok(!r.ok);
  assert.match(r.text, /lib: versioned by its upstream commit, but 7654321 is not/);
});

test("code vendored inside a fork needs an entry of its own", () => {
  const r = checkProject(fixtureProject((l) => { l.components.splice(1, 1); return l; }));
  assert.ok(!r.ok);
  assert.match(r.text, /fork\/vendor\/lib: vendored, but not in docs\/components.cdx.json/);
});

test("check treats a README next to vendored code as the project's own file", () => {
  const dir = fixtureProject();
  writeFileSync(join(dir, "fork", "vendor", "README.md"), "what is vendored here, and why\n");
  const r = checkProject(dir);
  assert.ok(r.ok, r.text);
});

// Edits the fixture list: makes `fork` own code (clockwork:own, no version, no upstream properties) and nests `lib`
// inside it, as Smoothie nests JUCE; then calls `edit`.
const asOwn = (edit = () => {}) => (l) => {
  const [fork, lib] = l.components.splice(0, 2);
  const upstream = ["upstream_commit", "commit_file", "commit_pattern", "modified", "version_file", "version_pattern"].map((n) => `clockwork:${n}`);
  fork.properties = [...fork.properties.filter((x) => !upstream.includes(x.name)), { name: "clockwork:own", value: "yes" }];
  delete fork.version;
  fork.components = [lib];
  l.components.unshift(fork);
  edit(l);
  return l;
};

test("check rejects own code with a version in the list, and checks nested entries, which scan must be able to look up", () => {
  const ok = checkProject(fixtureProject(asOwn()));
  assert.ok(ok.ok, ok.text);
  assert.match(ok.text, /fixture: 2 components/, "the nested lib is counted");

  const versioned = checkProject(fixtureProject(asOwn((l) => { l.components[0].version = "1.0"; })));
  assert.ok(!versioned.ok);
  assert.match(versioned.text, /fork: own code must have no version in the list \(target sets it to the document's version\)/);

  const unsourced = checkProject(fixtureProject(asOwn((l) => {
    const inside = l.components[0].components[0];
    inside.properties = inside.properties.filter((x) => x.name !== "clockwork:upstream_commit" && x.name !== "clockwork:version_from");
  })));
  assert.ok(!unsourced.ok);
  assert.match(unsourced.text, /lib: no clockwork:upstream_commit or clockwork:advisory_search, so scan could not look it up/);
});

// Code we forked and maintain as our own is listed as an ancestor in the
// subject's pedigree, not as a component.
const asAncestor = (l) => {
  const [fork] = l.components.splice(0, 1);
  l.metadata.component.pedigree = { ancestors: [fork] };
  return l;
};

test("an ancestor is checked against its upstream commit, appears in each document's metadata and is not scanned", async () => {
  const dir = fixtureProject(asAncestor);
  assert.ok(checkProject(dir).ok);
  const moved = checkProject(fixtureProject((l) => {
    asAncestor(l).metadata.component.pedigree.ancestors[0].properties.find((x) => x.name === "clockwork:upstream_commit").value = "f".repeat(40);
    return l;
  }));
  assert.ok(!moved.ok);
  assert.match(moved.text, /fork: fork\/VERSION.h records upstream commit abcdef1, the list records f{40}/);

  const outdir = join(dir, "sbom");
  execFileSync("node", [script, "--root", dir, "target", "web", outdir, "v1"], { encoding: "utf8" });
  const file = join(outdir, "fixture-web.cdx.json");
  const own = JSON.parse(readFileSync(file, "utf8"));
  assert.deepEqual(own.metadata.component.pedigree.ancestors.map((a) => a.name), ["fork"]);
  assert.deepEqual(own.components.map((c) => c.name).sort(), ["clockwork", "lib"]);

  const queried = [];
  const osv = async (qs) => { queried.push(...qs); return qs.map(() => []); };
  await scan([file], { ...quiet, osv, tag: recorded, vex: { vulnerabilities: [] } });
  assert.ok(queried.length > 0);
  assert.ok(!queried.some((q) => q.commit === fork), "the ancestor is not looked up");
});

test("a project's scan applies clockwork's VEX statements from the pin as well as its own", () => {
  const dir = fixtureProject();
  writeFileSync(join(dir, "docs", "vex.cdx.json"), JSON.stringify({ vulnerabilities: [{ id: "TEST-1", affects: [{ ref: "fork" }], analysis: { state: "not_affected" } }] }));
  const ids = readVex(project(dir)).vulnerabilities.map((v) => v.id);
  const clockworks = JSON.parse(readFileSync(join(root, "docs", "vex.cdx.json"), "utf8")).vulnerabilities.map((v) => v.id);
  assert.deepEqual(ids, ["TEST-1", ...clockworks]);
});

// A chain of pins (Sonic Pi's shape): a top project pins a middle one, which
// pins clockwork. Each is a git checkout, as a submodule is.
const git = (dir, ...args) => execFileSync("git", ["-C", dir, "-c", "user.name=t", "-c", "user.email=t@t", ...args], { encoding: "utf8", stdio: "pipe" });
function commitAll(dir) {
  git(dir, "init", "-q");
  git(dir, "add", "-A");
  git(dir, "commit", "-q", "-m", "fixture");
  return git(dir, "rev-parse", "HEAD").trim();
}
function bareProject(dir, name, pins, extra = {}) {
  mkdirSync(join(dir, "docs"), { recursive: true });
  const p = (n, value) => ({ name: `clockwork:${n}`, value });
  writeFileSync(join(dir, "docs", "components.cdx.json"), JSON.stringify({
    bomFormat: "CycloneDX", specVersion: "1.6", version: 1,
    metadata: { component: { type: "application", "bom-ref": name, name }, properties: [p("vendor-dirs", ""), p("pins", pins)] },
    components: [],
  }));
  if (extra.vex) writeFileSync(join(dir, "docs", "vex.cdx.json"), JSON.stringify({ vulnerabilities: [extra.vex] }));
}
function chain() {
  const top = mkdtempSync(join(tmpdir(), "clockwork-sbom-chain-"));
  process.on("exit", () => rmSync(top, { recursive: true, force: true }));
  const mid = join(top, "mid");
  fixtureProject((l) => l, mid);
  const midCommit = commitAll(mid);
  return { top, mid, midCommit };
}
const linkTo = (component, doc) => component.externalReferences.find((r) => r.type === "bom").url === `urn:cdx:${doc.serialNumber.replace(/^urn:uuid:/, "")}/1`;

test("each project in a chain of pins lists its direct pins, linked to their documents", () => {
  const { top, midCommit } = chain();
  bareProject(top, "top", "mid");
  const outdir = join(top, "sbom");
  execFileSync("node", [script, "--root", top, "target", "web", outdir, "v1"], { encoding: "utf8" });
  const read = (n) => JSON.parse(readFileSync(join(outdir, `${n}-web.cdx.json`), "utf8"));
  const [own, mid, cw] = [read("top"), read("fixture"), read("clockwork")];
  assert.deepEqual(own.components.map((c) => c.name), ["fixture"]);
  assert.equal(own.components[0].version, midCommit.slice(0, 7));
  assert.ok(linkTo(own.components[0], mid));
  const pinned = mid.components.find((c) => c.name === "clockwork");
  assert.ok(linkTo(pinned, cw));
  assert.ok(!own.components.some((c) => c.name === "clockwork"), "a pin's pins are reached through it, not listed again");
});

test("a project pinned twice at one commit is written once and linked from both", () => {
  const { top } = chain();
  bareProject(top, "top", "mid,mid/clockwork");
  const outdir = join(top, "sbom");
  const text = execFileSync("node", [script, "--root", top, "target", "web", outdir, "v1"], { encoding: "utf8" });
  assert.equal(text.match(/clockwork-web\.cdx\.json/g).length, 1);
  const own = JSON.parse(readFileSync(join(outdir, "top-web.cdx.json"), "utf8"));
  const cw = JSON.parse(readFileSync(join(outdir, "clockwork-web.cdx.json"), "utf8"));
  const mid = JSON.parse(readFileSync(join(outdir, "fixture-web.cdx.json"), "utf8"));
  assert.ok(linkTo(own.components.find((c) => c.name === "clockwork"), cw));
  assert.ok(linkTo(mid.components.find((c) => c.name === "clockwork"), cw));
});

test("a project pinned at two commits stops the run", () => {
  const { top } = chain();
  const other = join(top, "other");
  bareProject(other, "clockwork", "");
  commitAll(other);
  bareProject(top, "top", "mid,other");
  let err = "";
  try {
    execFileSync("node", [script, "--root", top, "target", "web", join(top, "sbom"), "v1"], { encoding: "utf8", stdio: "pipe" });
  } catch (e) {
    err = e.stderr.toString();
  }
  assert.match(err, /clockwork is pinned at [0-9a-f]{7} and at [0-9a-f]{7} \(other\)/);
});

test("the VEX statements of every project in the chain apply, each tree once", () => {
  const { top } = chain();
  bareProject(top, "top", "mid,mid/clockwork", { vex: { id: "TOP-1", affects: [{ ref: "x" }], analysis: { state: "not_affected" } } });
  writeFileSync(join(top, "mid", "docs", "vex.cdx.json"), JSON.stringify({ vulnerabilities: [{ id: "MID-1", affects: [{ ref: "fork" }], analysis: { state: "not_affected" } }] }));
  const ids = readVex(project(top)).vulnerabilities.map((v) => v.id);
  const clockworks = JSON.parse(readFileSync(join(root, "docs", "vex.cdx.json"), "utf8")).vulnerabilities.map((v) => v.id);
  assert.deepEqual(ids, ["TOP-1", "MID-1", ...clockworks]);
});

// A build with other options is a different product and gets its own
// document: Debian's package turns the plugin hosts off (-DCLOCKWORK_PLUGINS=OFF),
// so its SBOM must not list CLAP or VST3, and must say which options it was
// built with. `--option NAME=ON|OFF` overrides a default; `--variant` names the
// document so it sits beside the default one.
test("a target built with other options gets a document of its own, listing only what that build compiles in", () => {
  execFileSync("node", [script, "target", "linux-x64", out, "test", "--option", "CLOCKWORK_PLUGINS=OFF", "--variant", "deb"],
               { encoding: "utf8", cwd: root });
  const deb = JSON.parse(readFileSync(join(out, "clockwork-linux-x64-deb.cdx.json"), "utf8"));
  const n = new Set(deb.components.map((c) => c.name.split(" ")[0]));
  for (const off of ["CLAP", "VST"]) assert.ok(!n.has(off), `the deb document lists ${off}`);
  assert.ok(n.has("oscpack"));
  assert.equal(deb.metadata.properties.find((p) => p.name === "clockwork:target").value, "linux-x64");
  assert.match(deb.metadata.properties.find((p) => p.name === "clockwork:build-options").value, /CLOCKWORK_PLUGINS=OFF/);
  // The default document is untouched by the variant.
  const dflt = JSON.parse(readFileSync(join(out, "clockwork-linux-x64.cdx.json"), "utf8"));
  assert.ok(new Set(dflt.components.map((c) => c.name.split(" ")[0])).has("CLAP"));
  // An option CMakeLists.txt does not define is a mistake, not a silent no-op.
  assert.throws(() => execFileSync("node", [script, "target", "linux-x64", out, "test", "--option", "CLOCKWORK_NOPE=OFF", "--variant", "x"],
                                   { encoding: "utf8", cwd: root, stdio: "pipe" }),
                /CLOCKWORK_NOPE/);
});

// clockwork configured with -DCLOCKWORK_RUST=OFF, as clockwork-sys configures it for a Rust program that links the
// crates itself (Sonic Pi's plugin). Those crates are in the program's lockfile and document, so clockwork's lists none.
test("with CLOCKWORK_RUST off, clockwork's document lists no crates except the forks", () => {
  execFileSync("node", [script, "target", "macos-arm64", out, "test", "--option", "CLOCKWORK_RUST=OFF", "--variant", "embedded"],
               { encoding: "utf8", cwd: root });
  const d = JSON.parse(readFileSync(join(out, "clockwork-macos-arm64-embedded.cdx.json"), "utf8"));
  // the forks keep their entries, with crates.io purls so scan can look them up; the cargo walk adds no crates
  const walked = d.components.filter((c) => c.purl?.startsWith("pkg:cargo/") && !prop(c, "path"));
  assert.deepEqual(walked.map((c) => c.name), [], "a crate of the umbrella in the embedded build's document");
  assert.ok(d.components.some((c) => c.name === "oscpack"));
  assert.ok(!d.metadata.properties.some((p) => p.name === "clockwork:cargo-features"));
});

test("`target all` writes clockwork's CI targets, not windows-arm64, which a product must ask for", () => {
  assert.ok(existsSync(join(out, "clockwork-windows-x64.cdx.json")));
  assert.ok(!existsSync(join(out, "clockwork-windows-arm64.cdx.json")));
});

// Makes a product shaped like Sonic Pi's plugin: a Rust program with its own Cargo manifest and lockfile, whose path
// dependencies are its own crate, a vendored fork (macOS only) and a crate from the engine it pins; a page whose npm
// packages ship on native targets; and its own list of targets. Returns its root.
function productProject({ deps = "", list = (l) => l } = {}) {
  const top = mkdtempSync(join(tmpdir(), "clockwork-sbom-product-"));
  process.on("exit", () => rmSync(top, { recursive: true, force: true }));
  const crate = (dir, name, version, extra = "") => {
    mkdirSync(join(dir, "src"), { recursive: true });
    writeFileSync(join(dir, "Cargo.toml"), `[package]\nname = "${name}"\nversion = "${version}"\nedition = "2021"\n${extra}`);
    writeFileSync(join(dir, "src", "lib.rs"), "");
  };
  const prod = join(top, "product");
  const engine = join(prod, "engine");
  bareProject(engine, "engine", "");
  crate(join(engine, "crate"), "engine-crate", "0.1.0");
  commitAll(engine);
  crate(join(prod, "helper"), "helper", "0.1.0");
  crate(join(prod, "external", "fork"), "fork", "0.6.5");
  crate(join(top, "stray"), "stray", "0.1.0");
  crate(prod, "product", "1.0.0",
    `\n[dependencies]\nhelper = { path = "helper" }\nengine-crate = { path = "engine/crate" }\n${deps}\n` +
    `[target.'cfg(target_os = "macos")'.dependencies]\nfork = { path = "external/fork" }\n`);
  execFileSync("cargo", ["generate-lockfile", "--offline", "--manifest-path", join(prod, "Cargo.toml")], { stdio: "pipe" });
  mkdirSync(join(prod, "page"));
  writeFileSync(join(prod, "page", "package.json"), JSON.stringify({ name: "page", dependencies: { leftpad: "^1.3.0" } }));
  writeFileSync(join(prod, "page", "package-lock.json"), JSON.stringify({ lockfileVersion: 3, packages: { "": { name: "page" }, "node_modules/leftpad": { version: "1.3.0", license: "MIT" } } }));
  const p = (n, value) => ({ name: `clockwork:${n}`, value });
  mkdirSync(join(prod, "docs"));
  writeFileSync(join(prod, "docs", "components.cdx.json"), JSON.stringify(list({
    bomFormat: "CycloneDX", specVersion: "1.6", version: 1,
    metadata: {
      component: { type: "application", "bom-ref": "product", name: "product" },
      properties: [p("vendor-dirs", "external"), p("pins", "engine"), p("cargo-manifest", "Cargo.toml"), p("npm", "page"),
                   p("targets", "macos-arm64,windows-arm64")],
    },
    components: [
      { type: "library", "bom-ref": "fork", name: "fork", version: "0.6.5", licenses: [{ expression: "MIT" }], properties: [
        p("path", "external/fork"), p("targets", "cargo"), p("version_file", "external/fork/Cargo.toml"),
        p("version_pattern", '^version = "([^"]+)"'), p("upstream_commit", fork), p("modified", "yes")] },
    ],
  }), null, 2));
  return prod;
}

test("a product's crates come from its lockfile, and each path dependency is its own, its pin's or a listed fork", () => {
  const prod = productProject();
  const c = checkProject(prod);
  assert.ok(c.ok, c.text);
  const outdir = join(prod, "sbom");
  execFileSync("node", [script, "--root", prod, "target", "all", outdir, "1.0.0"], { encoding: "utf8" });
  const read = (n) => JSON.parse(readFileSync(join(outdir, n), "utf8"));
  // only the product's targets are written, for it and for its pins
  assert.deepEqual(readdirSync(outdir).sort(),
    ["engine-macos-arm64.cdx.json", "engine-windows-arm64.cdx.json", "product-macos-arm64.cdx.json", "product-windows-arm64.cdx.json"]);
  const mac = read("product-macos-arm64.cdx.json");
  const win = read("product-windows-arm64.cdx.json");
  // helper is the product's own crate and engine-crate is the engine's: neither becomes a component
  assert.deepEqual(mac.components.map((x) => x.name), ["engine", "fork", "leftpad"]);
  assert.deepEqual(win.components.map((x) => x.name), ["engine", "leftpad"], "the fork is a macOS dependency");
  const f = mac.components.find((x) => x.name === "fork");
  assert.equal(f.purl, undefined, "the fork is the list's entry, not a crates.io package");
  assert.equal(prop(f, "modified"), "yes");
  assert.equal(mac.metadata.properties.find((x) => x.name === "clockwork:cargo-manifest").value, "Cargo.toml");
});

test("a path dependency no list accounts for fails the run", () => {
  const prod = productProject({ deps: 'stray = { path = "../stray" }' });
  let err = "";
  try {
    execFileSync("node", [script, "--root", prod, "target", "macos-arm64", join(prod, "sbom"), "1.0.0"], { encoding: "utf8", stdio: "pipe" });
  } catch (e) {
    err = e.stderr.toString();
  }
  assert.match(err, /stray 0\.1\.0: a path dependency .*stray.* that no list accounts for/);
});

test("check fails when a clockwork:submodule entry's commit differs from the checked-out commit", () => {
  const dir = fixtureProject();
  const lib = join(dir, "fork", "vendor", "lib");
  writeFileSync(join(lib, "lib.c"), "");
  const head = commitAll(lib);
  const file = join(dir, "docs", "components.cdx.json");
  const edit = (commit) => {
    const l = JSON.parse(readFileSync(file, "utf8"));
    const c = l.components.find((x) => x.name === "lib");
    c.version = commit.slice(0, 7);
    c.properties.find((x) => x.name === "clockwork:upstream_commit").value = commit;
    if (!c.properties.some((x) => x.name === "clockwork:submodule")) c.properties.push({ name: "clockwork:submodule", value: "yes" });
    writeFileSync(file, JSON.stringify(l, null, 2));
  };
  edit(head);
  const good = checkProject(dir);
  assert.ok(good.ok, good.text);
  edit("1234567" + "0".repeat(33));
  const bad = checkProject(dir);
  assert.ok(!bad.ok);
  assert.match(bad.text, new RegExp(`lib: fork/vendor/lib is checked out at ${head.slice(0, 7)}, the list records 1234567`));
});

// Makes a fake CMake build directory: CMakeCache.txt holds the options it was configured with, and
// compile_commands.json (plus any --compiled file) the files it compiled.
function cmakeBuild(source, cache, commands) {
  const dir = mkdtempSync(join(tmpdir(), "clockwork-sbom-build-"));
  process.on("exit", () => rmSync(dir, { recursive: true, force: true }));
  writeFileSync(join(dir, "CMakeCache.txt"), [`CMAKE_HOME_DIRECTORY:INTERNAL=${source}`, ...cache].join("\n") + "\n");
  writeFileSync(join(dir, "compile_commands.json"), JSON.stringify(commands(dir)));
  return dir;
}
const sbomRun = (args) => {
  try {
    return { ok: true, text: execFileSync("node", [script, ...args], { encoding: "utf8", stdio: "pipe" }) };
  } catch (e) {
    return { ok: false, text: e.stdout.toString() + e.stderr.toString() };
  }
};

test("--build reads the options from CMakeCache.txt and fails on compiled files no list accounts for", () => {
  const top = mkdtempSync(join(tmpdir(), "clockwork-sbom-built-"));
  process.on("exit", () => rmSync(top, { recursive: true, force: true }));
  mkdirSync(join(top, "extra"));
  const p = (n, value) => ({ name: `clockwork:${n}`, value });
  const dir = fixtureProject((l) => {
    l.metadata.properties.push(p("own-dirs", "../extra"));
    // a library the build fetches into one of the product's directories
    l.components.push({ type: "library", "bom-ref": "gen", name: "gen", version: "2.0", licenses: [{ expression: "MIT" }], properties: [
      p("fetch", "gen"), p("build-path", "out/gen, out/gen-x64"), p("targets", "native"), p("upstream_commit", lib)] });
    // a vendor directory that is a single component (like SuperSonic's sc3-plugins)
    l.metadata.properties.find((x) => x.name === "clockwork:vendor-dirs").value = "fork/vendor,third";
    l.components.push({ type: "library", "bom-ref": "third", name: "third", version: "1234567", licenses: [{ expression: "MIT" }], properties: [
      p("path", "third"), p("targets", "native"), p("version_from", "upstream_commit"), p("upstream_commit", lib)] });
    return l;
  }, join(top, "fixture"));
  mkdirSync(join(dir, "third"));
  writeFileSync(join(dir, "third", "t.c"), "");
  const cw = (...parts) => join(root, ...parts);
  const good = (b) => [
    // an include directory that is itself a vendor directory: allowed, since check requires an entry for everything in it
    { directory: b, file: cw("src", "vendor", "oscpack", "osc", "OscTypes.cpp"),
      arguments: ["c++", `-I${cw("src")}`, `-I${cw("src", "vendor")}`, "-isystem", "/usr/include", "-c", cw("src", "vendor", "oscpack", "osc", "OscTypes.cpp")] },
    { directory: dir, file: "third/t.c", arguments: ["cc", "-c", "third/t.c"] },
    { directory: dir, file: "fork/a.c", command: "cc -I../extra -c fork/a.c" },
    { directory: dir, file: join(top, "extra", "b.c"), arguments: ["cc", "-c", join(top, "extra", "b.c")] },
    { directory: dir, file: join(dir, "out", "gen", "g.c"), arguments: ["cc", "-c", join(dir, "out", "gen", "g.c")] },
    // a build-path can list one build per architecture
    { directory: dir, file: join(dir, "out", "gen-x64", "g.c"), arguments: ["cc", "-c", join(dir, "out", "gen-x64", "g.c")] },
    { directory: b, file: join(b, "generated", "config.cpp"), arguments: ["c++", "-c", join(b, "generated", "config.cpp")] },
  ];
  const cache = ["CLOCKWORK_PLUGINS:BOOL=OFF", "PRJ_THING:BOOL=ON"];
  const own = join(top, "own.json");
  writeFileSync(own, JSON.stringify([{ directory: dir, file: cw("src", "embed", "clockwork_embed.cpp"), arguments: ["c++", "-c", cw("src", "embed", "clockwork_embed.cpp")] }]));

  const b1 = cmakeBuild(dir, cache, good);
  const outdir = join(top, "sbom");
  const r = sbomRun(["--root", dir, "target", "macos-arm64", outdir, "v1", "--build", b1, "--compiled", own]);
  assert.ok(r.ok, r.text);
  assert.match(r.text, /8 compiled files/);
  const cwDoc = JSON.parse(readFileSync(join(outdir, "clockwork-macos-arm64.cdx.json"), "utf8"));
  const n = new Set(cwDoc.components.map((c) => c.name.split(" ")[0]));
  for (const off of ["CLAP", "VST"]) assert.ok(!n.has(off), `the build's document lists ${off}, which its cache turned off`);
  assert.match(cwDoc.metadata.properties.find((x) => x.name === "clockwork:build-options").value, /CMakeCache\.txt.*CLOCKWORK_PLUGINS=OFF/);

  // A statement's clockwork:compiles_only rule: every file the build compiled from the component must match it, and
  // the document that lists the component records the check. The build compiled third/t.c.
  const vexFile = join(dir, "docs", "vex.cdx.json");
  const withRule = (rule, ref = "third") => writeFileSync(vexFile, JSON.stringify({ bomFormat: "CycloneDX", specVersion: "1.6", version: 1, vulnerabilities: [
    { id: "CVE-2000-0002", affects: [{ ref }], analysis: { state: "not_affected", justification: "code_not_present" }, properties: [p("compiles_only", rule)] }] }));
  const ruled = (n) => sbomRun(["--root", dir, "target", "macos-arm64", join(top, `sbom-rule-${n}`), "v1", "--build", b1, "--compiled", own]);
  const records = (n, project) => JSON.parse(readFileSync(join(top, `sbom-rule-${n}`, `${project}-macos-arm64.cdx.json`), "utf8"))
    .metadata.properties.filter((x) => x.name === "clockwork:compiles_only").map((x) => x.value);
  for (const [n, rule] of ["third/t.c", "third/u.c, third/*.c"].entries()) {
    withRule(rule);
    const r = ruled(n);
    assert.ok(r.ok, r.text);
    assert.deepEqual(records(n, "fixture"), [`CVE-2000-0002 third: ${rule} (1 compiled file)`]);
    assert.deepEqual(records(n, "clockwork"), [], "clockwork's document does not list third");
  }
  for (const [n, rule, shown] of [[2, "third/u.c", "third/u.c"], [3, "fork/t.c", "fork/t.c"], [4, "", "no file"]]) {
    withRule(rule);
    const r = ruled(n);
    assert.ok(!r.ok, rule);
    assert.ok(r.text.includes(`third/t.c: compiled from third, and CVE-2000-0002's clockwork:compiles_only rule lists only ${shown}`), r.text);
    assert.ok(!existsSync(join(top, `sbom-rule-${n}`)), "documents written for a build that breaks a rule");
  }
  withRule("third/t.c", "nothing");
  assert.match(ruled(5).text, /CVE-2000-0002's clockwork:compiles_only rule is for nothing, which no list has a directory for/);
  rmSync(vexFile);

  // failures: vendored code with no entry, a file outside every project, and a compiled component the options exclude
  const b2 = cmakeBuild(dir, cache, (b) => [
    ...good(b),
    { directory: dir, file: "fork/vendor/other/y.c", arguments: ["cc", "-c", "fork/vendor/other/y.c"] },
    { directory: dir, file: "/nowhere/z.c", arguments: ["cc", "-c", "/nowhere/z.c"] },
    { directory: b, file: join(b, "_deps", "vst3_pluginterfaces-src", "base", "x.cpp"),
      arguments: ["c++", `-I${join(dir, "fork", "vendor", "other")}`, "-c", join(b, "_deps", "vst3_pluginterfaces-src", "base", "x.cpp")] },
  ]);
  const outdir2 = join(top, "sbom2");
  const bad = sbomRun(["--root", dir, "target", "macos-arm64", outdir2, "v1", "--build", b2, "--compiled", own]);
  assert.ok(!bad.ok);
  assert.match(bad.text, /fork\/vendor\/other\/y\.c: vendored code \(under fork\/vendor\) that no entry of fixture's list covers/);
  assert.match(bad.text, /\/nowhere\/z\.c: compiled, but in no project, component or own directory/);
  assert.match(bad.text, /x\.cpp: VST 3 pluginterfaces's, which clockwork's document for macos-arm64 does not list/);
  assert.match(bad.text, /fork\/vendor\/other: an include directory of vendored code/);
  assert.ok(!existsSync(outdir2), "documents written for a build that does not match them");

  // fails on a build configured from a project outside the chain
  const elsewhere = cmakeBuild(top, cache, good);
  assert.match(sbomRun(["--root", dir, "target", "macos-arm64", join(top, "sbom3"), "v1", "--build", elsewhere]).text,
               /configured from .*, which is not fixture or a project it pins/);
  // --build takes one target, not all, and doesn't accept --option
  assert.match(sbomRun(["--root", dir, "target", "all", outdir, "v1", "--build", b1]).text, /--build names one target's build/);
  assert.match(sbomRun(["--root", dir, "target", "macos-arm64", outdir, "v1", "--build", b1, "--option", "CLOCKWORK_LINK=OFF", "--variant", "x"]).text,
               /--build takes the options from the build/);
});

// The sandbox module: the Emscripten build of the engine that wasm2c translates to C for a native host.
test("the module target lists components of the web target's module only, with CLOCKWORK_SANDBOX_MODULE on and no npm package", () => {
  execFileSync("node", [script, "target", "module", out], { stdio: "pipe" });
  const doc = JSON.parse(readFileSync(join(out, "clockwork-module.cdx.json"), "utf8"));
  const meta = (n) => doc.metadata.properties.find((x) => x.name === `clockwork:${n}`).value;
  assert.equal(meta("target"), "module");
  assert.equal(meta("triple"), "wasm32-unknown-emscripten");
  assert.equal(meta("build-options"), "CMakeLists.txt defaults, CLOCKWORK_SANDBOX_MODULE=ON");
  assert.ok(doc.components.some((c) => c.purl?.startsWith("pkg:cargo/")), "the module's document lists no crate");
  assert.ok(!doc.components.some((c) => c.purl?.startsWith("pkg:npm/")), "the module's document lists an npm package");
  const inWeb = new Set(docs.web.components.map((c) => `${c.name}@${c.version}`));
  for (const c of doc.components) assert.ok(inWeb.has(`${c.name}@${c.version}`), `${c.name} ${c.version} is in the module's document and not in the web target's`);
  // Emscripten links its system libraries into both
  for (const d of [doc, docs.web]) {
    const emscripten = d.components.find((c) => c.name === "Emscripten system libraries");
    assert.deepEqual(emscripten.components.map((c) => c["bom-ref"]), ["musl", "llvm-runtime-libraries", "dlmalloc"]);
  }
  assert.ok(!names("macos-arm64").has("Emscripten"), "a native document lists Emscripten's libraries");
});

test("check holds a toolchain's entry to the version the tree pins, and a nested entry to a file and a pattern", () => {
  const p = (n, value) => ({ name: `clockwork:${n}`, value });
  const pinned = [p("version_file", "toolchain.txt"), p("version_pattern", "emscripten (\\S+)")];
  const inToolchain = [p("toolchain_file", "libc/VERSION"), p("toolchain_pattern", "^(\\S+)")];
  const run = ({ top = pinned, nested = inToolchain, toolchain = "emscripten", pin = "4.0.21" } = {}) => {
    const dir = fixtureProject((l) => {
      l.components.push({ type: "library", "bom-ref": "tc", name: "tc", version: "4.0.21",
        properties: [p("toolchain", toolchain), p("targets", "web"), p("upstream_commit", lib), ...top],
        components: [{ type: "library", "bom-ref": "tc-libc", name: "tc-libc", version: "1.2.5", properties: [p("toolchain", toolchain), p("upstream_commit", fork), ...nested] }] });
      return l;
    });
    writeFileSync(join(dir, "toolchain.txt"), `emscripten ${pin}\n`);
    return checkProject(dir);
  };
  const good = run();
  assert.ok(good.ok, good.text);
  assert.match(run({ pin: "4.0.22" }).text, /tc: toolchain\.txt says 4\.0\.22, the list says 4\.0\.21/);
  assert.match(run({ top: [] }).text, /tc: a toolchain's entry needs clockwork:version_file and clockwork:version_pattern/);
  assert.match(run({ nested: [inToolchain[0]] }).text, /tc-libc: clockwork:toolchain_file and clockwork:toolchain_pattern go together/);
  assert.match(run({ toolchain: "gcc" }).text, /tc: clockwork:toolchain is "gcc", and the only toolchain this script reads is emscripten/);
});

test("a module's documents are held to its build's Emscripten, and a native build that links the module refers to them", () => {
  const top = mkdtempSync(join(tmpdir(), "clockwork-sbom-module-"));
  process.on("exit", () => rmSync(top, { recursive: true, force: true }));
  // An Emscripten with the versions clockwork's list records: the files its toolchain entries name.
  const listed = list.components.find((c) => c["bom-ref"] === "emscripten-system-libraries");
  const nested = (ref) => listed.components.find((c) => c["bom-ref"] === ref).version;
  const em = join(top, "emscripten");
  const emFile = (name, text) => { mkdirSync(dirname(join(em, name)), { recursive: true }); writeFileSync(join(em, name), text); };
  const toolchainFile = join(em, "cmake", "Modules", "Platform", "Emscripten.cmake");
  emFile("cmake/Modules/Platform/Emscripten.cmake", "");
  emFile("emscripten-version.txt", `${listed.version}-git\n`);
  emFile("system/lib/libc/musl/VERSION", `${nested("musl")}\n`);
  for (const lib of ["libcxx", "libcxxabi", "compiler-rt", "libunwind"]) {
    emFile(`system/lib/${lib}/readme.txt`, `These files are from the llvm-project based on release ${nested("llvm-runtime-libraries")}.\n`);
  }
  emFile("system/lib/dlmalloc.c", `/*\n * Version ${nested("dlmalloc")} Wed Aug 29 06:57:58 2012  Doug Lea\n */\n`);

  const dir = fixtureProject((l) => l, join(top, "fixture"));
  const build = (name, cache, commands) => {
    const b = join(top, name);
    mkdirSync(b, { recursive: true });
    writeFileSync(join(b, "CMakeCache.txt"), [`CMAKE_HOME_DIRECTORY:INTERNAL=${dir}`, ...cache].join("\n") + "\n");
    writeFileSync(join(b, "compile_commands.json"), JSON.stringify(commands));
    return b;
  };
  const own = { directory: dir, file: "fork/a.c", arguments: ["cc", "-c", "fork/a.c"] };

  // The module's build: an Emscripten configure with CLOCKWORK_SANDBOX_MODULE on, which writes the module's C.
  const sandbox = join(top, "module-build", "sandbox");
  mkdirSync(sandbox, { recursive: true });
  writeFileSync(join(sandbox, "clockwork_module.h"), "/* the module's header */\n");
  writeFileSync(join(sandbox, "clockwork_module_0.c"), "/* the module's C */\n");
  const mb = build("module-build", [`CMAKE_TOOLCHAIN_FILE:FILEPATH=${toolchainFile}`, "CLOCKWORK_SANDBOX_MODULE:BOOL=ON", `CLOCKWORK_SANDBOX_DIR:PATH=${sandbox}`], [own]);
  const moduleDocs = join(sandbox, "sbom");
  const moduleRun = (target = "module", outdir = moduleDocs) => sbomRun(["--root", dir, "target", target, outdir, "v1", "--build", mb]);
  const m = moduleRun();
  assert.ok(m.ok, m.text);
  assert.deepEqual(readdirSync(moduleDocs).sort(), ["clockwork-module.cdx.json", "fixture-module.cdx.json"]);
  const read = (folder, name) => JSON.parse(readFileSync(join(folder, name), "utf8"));
  const sha = (doc) => doc.metadata.properties.find((x) => x.name === "clockwork:module-sha256")?.value;
  const cwModule = read(moduleDocs, "clockwork-module.cdx.json");
  const fixtureModule = read(moduleDocs, "fixture-module.cdx.json");
  assert.match(sha(cwModule), /^[0-9a-f]{64}$/);
  assert.equal(sha(fixtureModule), sha(cwModule));
  assert.ok(cwModule.components.some((c) => c.name === "Emscripten system libraries"));

  // the build is the module target's, and no other's
  assert.match(moduleRun("web", join(top, "wrong")).text, /has CLOCKWORK_SANDBOX_MODULE ON, so it is the module target's build, not web's/);
  assert.match(moduleRun("macos-arm64", join(top, "wrong")).text, /was configured with Emscripten, and macos-arm64 is not an Emscripten target/);
  // an Emscripten other than the one the list records, and another musl inside it
  emFile("emscripten-version.txt", "4.0.1\n");
  emFile("system/lib/libc/musl/VERSION", "1.2.4\n");
  const other = moduleRun("module", join(top, "wrong"));
  assert.ok(!other.ok);
  assert.ok(other.text.includes(`Emscripten system libraries: emscripten-version.txt of the build's Emscripten (${em}) records 4.0.1, clockwork's list records ${listed.version}`), other.text);
  assert.ok(other.text.includes(`musl: system/lib/libc/musl/VERSION of the build's Emscripten (${em}) records 1.2.4, clockwork's list records ${nested("musl")}`), other.text);
  assert.ok(!existsSync(join(top, "wrong")), "documents written for a build with another Emscripten");
  emFile("emscripten-version.txt", `"${listed.version}"\n`);   // as a release's file has it
  emFile("system/lib/libc/musl/VERSION", `${nested("musl")}\n`);
  assert.ok(moduleRun().ok);
  const shaNow = sha(read(moduleDocs, "fixture-module.cdx.json"));

  // A native build that links the module: its CMakeCache.txt names the module's folder, and it compiles the module's C.
  const nb = build("native-build", [`CLOCKWORK_SANDBOX_DIR:PATH=${sandbox}`],
                   [own, { directory: top, file: join(sandbox, "clockwork_module_0.c"), arguments: ["cc", `-I${sandbox}`, "-c", join(sandbox, "clockwork_module_0.c")] }]);
  const nativeRun = (outdir) => sbomRun(["--root", dir, "target", "macos-arm64", outdir, "v1", "--build", nb]);
  const outN = join(top, "sbom-native");
  const n = nativeRun(outN);
  assert.ok(n.ok, n.text);
  assert.match(n.text, /\b1 {2}clockwork sandbox module\n/);
  assert.deepEqual(readdirSync(outN).sort(), ["clockwork-macos-arm64.cdx.json", "clockwork-module.cdx.json", "fixture-macos-arm64.cdx.json", "fixture-module.cdx.json"]);
  for (const name of ["clockwork-module.cdx.json", "fixture-module.cdx.json"]) {
    assert.equal(readFileSync(join(outN, name), "utf8"), readFileSync(join(moduleDocs, name), "utf8"), `${name} is not the module's document`);
  }
  // clockwork's document lists the module, referring to the module's top document: the fixture's, which pins clockwork
  const entry = read(outN, "clockwork-macos-arm64.cdx.json").components.find((c) => c["bom-ref"] === "clockwork-sandbox-module");
  const topDoc = read(outN, "fixture-module.cdx.json");
  assert.equal(entry.version, "v1");
  assert.deepEqual(entry.externalReferences, [{ type: "bom", url: `urn:cdx:${topDoc.serialNumber.replace(/^urn:uuid:/, "")}/1`, comment: "fixture-module.cdx.json" }]);
  assert.equal(prop(entry, "module-sha256"), shaNow);
  assert.equal(lookup(entry).kind, "own");
  assert.ok(!read(outN, "fixture-macos-arm64.cdx.json").components.some((c) => c["bom-ref"] === "clockwork-sandbox-module"));

  // the module's C changed after its documents were written
  writeFileSync(join(sandbox, "clockwork_module_0.c"), "/* C from another build */\n");
  const stale = nativeRun(join(top, "sbom-stale"));
  assert.ok(!stale.ok);
  assert.match(stale.text, /clockwork-module\.cdx\.json records [0-9a-f]{64} for the module's C, and the C in .* hashes to [0-9a-f]{64}: the documents are from another build of the module/);
  assert.ok(!existsSync(join(top, "sbom-stale")));
  // the module has no documents
  rmSync(moduleDocs, { recursive: true });
  assert.match(nativeRun(join(top, "sbom-none")).text, /the build links the sandbox module in .*, which has no documents \(sbom\/\*-module\.cdx\.json\)/);
});

test("--build reads the include directories that a compile command takes from a response file", () => {
  const top = mkdtempSync(join(tmpdir(), "clockwork-sbom-rsp-"));
  process.on("exit", () => rmSync(top, { recursive: true, force: true }));
  const dir = fixtureProject((l) => l, join(top, "fixture"));
  mkdirSync(join(dir, "fork", "vendor", "other"));
  // CMake writes one for an Emscripten build's include directories, and names it relative to the command's directory
  writeFileSync(join(top, "includes.rsp"), `-I"${join(dir, "fork")}" -isystem "${join(dir, "fork", "vendor", "other")}"\n`);
  const b = cmakeBuild(dir, [], () => [{ directory: top, file: join(dir, "fork", "a.c"), command: `cc @includes.rsp -c ${join(dir, "fork", "a.c")}` }]);
  const run = () => sbomRun(["--root", dir, "target", "macos-arm64", join(top, "sbom"), "v1", "--build", b]);
  const r = run();
  assert.ok(!r.ok);
  assert.match(r.text, /1 compiled files and 2 include directories/);
  assert.match(r.text, /fork\/vendor\/other: an include directory of vendored code \(under fork\/vendor\) that no entry of fixture's list covers/);
  rmSync(join(top, "includes.rsp"));
  assert.match(run().text, /a\.c is compiled with the response file .*includes\.rsp, which does not exist/);
});
