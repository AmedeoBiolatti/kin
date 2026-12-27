// Narrow optional jobs only when every changed path has a known owner.
// Required compiler jobs and the four Release GPU jobs run for every code PR.
function plan(paths, event) {
  const full = { full: true, camp: true, siege: true };
  if (event !== "pull_request" || !paths?.length) return full;
  const result = { full: false, camp: false, siege: false };
  for (const path of paths) {
    if (path.startsWith("examples/camp_walk/")) result.camp = true;
    else if (path.startsWith("examples/signal_siege/") || path.startsWith("examples/content/")) result.siege = true;
    else if (/^tools\/(verify_game|game_(quality|feedback|references|report|update)|check_game_install|distribute_game)\.py$/.test(path))
      result.camp = result.siege = true;
    else if (path === "docs/third_party_notices.md" || !/^(docs\/|[^/]+\.md$)/.test(path)) return full;
  }
  return result;
}

module.exports = plan;
if (require.main === module) {
  const paths = process.argv.slice(2);
  if (paths[0] === "--test") {
    const assert = require("node:assert/strict");
    const camp = "examples/camp_walk/main.cpp";
    const siege = "examples/signal_siege/quality.json";
    const pr = files => plan(files, "pull_request");
    assert.deepEqual(pr([camp, "docs/testing.md"]), {full: false, camp: true, siege: false});
    assert.deepEqual(pr([siege]), {full: false, camp: false, siege: true});
    assert.deepEqual(pr([camp, siege]), pr(["tools/verify_game.py"]));
    for (const path of ["engine/core.cpp", "cmake/kin_game.cmake", "docs/third_party_notices.md", "unknown"])
      assert.ok(pr([camp, path]).full);
    assert.ok(pr(null).full && plan([camp], "schedule").full);
  } else console.log(plan(paths, "pull_request"));
}
