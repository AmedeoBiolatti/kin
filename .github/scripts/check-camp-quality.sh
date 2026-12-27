#!/usr/bin/env bash
# Called under Xvfb from the existing shipping build.
set -euo pipefail
archive=$1
suite=examples/camp_walk/quality.json
runner=(python3 -B tools/verify_game.py "$archive" --run camp_walk --gpu --hardware ci-lavapipe)
mkdir -p out/runs/camp-quality
if [[ -n "${REFERENCE_RUN:-}" || -n "${REFERENCE_SHA:-}" ]]; then
  [[ "$REFERENCE_RUN" =~ ^[0-9]+$ && "$REFERENCE_SHA" =~ ^[a-f0-9]{64}$ ]]
  comparison=(--quality "$suite" --references approved --reference-sha256 "$REFERENCE_SHA")
else
  echo "::warning::No approved reference pin. Testing repeatability only. Review the recording before promotion."
  "${runner[@]}" --quality "$suite" --record --quality-out out/runs/camp-recording --output out/runs/camp-recording/record.json
  # The second run is a determinism check. Keep these transient references
  # separate from any approved manifest and never promote them automatically.
  mkdir -p out/runs/unapproved/references
  cp "$suite" out/runs/unapproved/suite.json
  for path in out/runs/camp-recording/run-*/*/frame-*.png; do
    name=$(basename "$(dirname "$path")")
    mkdir -p "out/runs/unapproved/references/$name"
    cp "$path" "out/runs/unapproved/references/$name/"
  done
  comparison=(--quality out/runs/unapproved/suite.json)
fi
"${runner[@]}" "${comparison[@]}" --quality-out out/runs/camp-quality --output out/runs/camp-quality/check.json
