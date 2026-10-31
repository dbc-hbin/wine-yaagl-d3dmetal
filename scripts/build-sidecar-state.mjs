#!/usr/bin/env node

import { spawnSync } from "node:child_process";
import { createHash } from "node:crypto";
import { readFileSync } from "node:fs";
import { dirname, join, resolve } from "node:path";
import { fileURLToPath } from "node:url";

const root = resolve(dirname(fileURLToPath(import.meta.url)), "..");
const crate = resolve(root, "d3dmetal-sidecar/state");
const target = "x86_64-apple-darwin";

export const SIDECAR_STATE_SOURCES = [
  "d3dmetal-sidecar/state/Cargo.toml", "d3dmetal-sidecar/state/Cargo.lock",
  "d3dmetal-sidecar/state/sidecar-state.h", "d3dmetal-sidecar/state/src/lib.rs",
  "d3dmetal-sidecar/state/src/async_pipeline.rs", "d3dmetal-sidecar/state/src/latency.rs",
  "d3dmetal-sidecar/state/src/latencyflex.rs", "d3dmetal-sidecar/state/src/pool.rs",
  "d3dmetal-sidecar/state/src/transport.rs",
  "scripts/build-sidecar-state.mjs",
];

// Builds the Rust state crate as an x86_64 static library under outputDirectory.
export function buildSidecarState(outputDirectory) {
  const cargo = process.env.CARGO || "cargo";
  const run = (command, args) => {
    // Static libraries for the macOS 14 sidecar deployment target.
    const result = spawnSync(command, args, { cwd: crate, encoding: "utf8",
      env: { ...process.env, MACOSX_DEPLOYMENT_TARGET: "14.0" } });
    if (result.error) throw result.error;
    if (result.status !== 0) throw new Error(result.stderr || `${command} ${args.join(" ")} failed`);
    return result.stdout.trim();
  };
  const targetDirectory = join(outputDirectory, "sidecar-state");
  const buildArgs = ["build", "--release", "--locked", "--target", target, "--target-dir", targetDirectory];
  run(cargo, buildArgs);
  const library = join(targetDirectory, target, "release/libyaagl_sidecar_state.a");
  return {
    library,
    manifest: {
      cargo: run(cargo, ["--version"]),
      rustc: run(process.env.RUSTC || "rustc", ["--version"]),
      target, deploymentTarget: "14.0", buildArgs: buildArgs.slice(0, -2),
      sha256: createHash("sha256").update(readFileSync(library)).digest("hex"),
    },
  };
}

if (process.argv[1] && resolve(process.argv[1]) === fileURLToPath(import.meta.url)) {
  if (process.argv.length !== 3) throw new Error("usage: node scripts/build-sidecar-state.mjs <output-dir>");
  console.log(JSON.stringify(buildSidecarState(resolve(process.argv[2])), null, 2));
}
