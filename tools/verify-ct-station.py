"""Run only simulated CT scans and archive recovery. Never counts as field acceptance."""
import argparse
import os
from pathlib import Path
import subprocess
import tempfile
import xml.etree.ElementTree as ET

ROOT = Path(__file__).resolve().parents[1]
SCAN = (
    "CtTrajectory.StepWindowExcludesBacklogTransitionAndConfiguredDiscards",
    "CtTrajectory.StepUsesOneBeamOneEpochAndOnlySettledSamples",
    "CtTrajectory.StepTxAndHelixSimulateSingleBeamButRejectAnyPhysicalDevice",
    "CtTrajectory.StepPauseRestartsOnceWithANewEpoch",
    "CtTrajectory.StepResumeRejectsExternalRotationBeforeRearming",
    "CtTrajectory.StepAbortDuringDiscardsDoesNotStoreOrRearm",
    "CtTrajectory.StepFailsOnLostDiscardFrameAndStops",
    "CtTrajectory.CircularRotationKeepsVerifiedStationaryLink",
    "CtTrajectory.TxOffsetIsSeparateFromDetectorOffset",
    "CtTrajectory.LinkedHelixKeepsInitialDifferenceAndDoesNotReleaseGear",
    "CtTrajectory.FreeRunningExecutorThreeTrajectoriesNoEncoderTriggers",
    "CtTrajectory.FreeRunningExecutorAbortAndLostFrameStopAllDevices",
)
RECOVERY = (
    "CtStation.RecoverSplitProjectionAndCheckStreamAgainstOffline",
    "CtStation.RejectChangedIndexAndDoNotPublishAbortedScan",
)


def run(exe, directory, name, expected):
    report = directory / (name + ".xml")
    log = directory / (name + ".log")
    command = [str(exe), "--gtest_filter=" + ":".join(expected), "--gtest_output=xml:" + str(report)]
    env = {k: v for k, v in os.environ.items() if not k.startswith("GTEST_")}
    try:
        with log.open("xb") as stream:
            subprocess.run(command, env=env, stdout=stream, stderr=subprocess.STDOUT,
                           cwd=exe.parent, check=True, timeout=120)
        rows = ET.parse(report).findall(".//testcase")
    except (OSError, subprocess.SubprocessError, ET.ParseError) as error:
        raise SystemExit(f"{name} failed. See {log} ({error})") from error
    passed = {row.get("classname") + "." + row.get("name") for row in rows
              if row.get("status") == "run" and row.get("result") == "completed"
              and all(row.find(tag) is None for tag in ("failure", "error", "skipped"))}
    if len(rows) != len(expected) or passed != set(expected):
        raise SystemExit(f"{name} missing, skipped or failed tests. See {report}")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("build", type=Path, help="CMake build directory with CtAcquisitionTest")
    parser.add_argument("--rounds", type=int, default=1)
    args = parser.parse_args()
    if args.rounds < 1:
        parser.error("rounds must be positive")
    exe = args.build.resolve() / ("CtAcquisitionTest.exe" if os.name == "nt" else "CtAcquisitionTest")
    if not exe.is_file():
        parser.error("build CtAcquisitionTest first")
    out = ROOT / "out"
    out.mkdir(exist_ok=True)
    directory = Path(tempfile.mkdtemp(prefix="station-simulation-", dir=out))
    print(f"Simulation evidence in {directory}", flush=True)
    for n in range(1, args.rounds + 1):
        run(exe, directory, f"scan-{n}", SCAN)
        for k in (1, 2):
            run(exe, directory, f"recovery-{n}-{k}", RECOVERY)
        print(f"Round {n}/{args.rounds} passed", flush=True)
    print(f"Simulation only. {len(SCAN) * args.rounds} scan tests and "
          f"{2 * len(RECOVERY) * args.rounds} recovery tests passed.")


if __name__ == "__main__":
    main()
