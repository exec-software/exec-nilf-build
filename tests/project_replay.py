#!/usr/bin/env python3
"""Run and replay generated Ny inputs through the project driver."""

import argparse
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile


def main():
    parser = argparse.ArgumentParser()
    for tool in ("builder", "tester", "compiler", "interpreter"):
        parser.add_argument("--" + tool, required=True, type=lambda name: Path(name).resolve())
    parser.add_argument("--llvm", choices=("ON", "OFF"), required=True)
    tools = parser.parse_args()
    env = {k: v for k, v in os.environ.items() if not k.startswith(("NY_", "NIL_"))}
    with tempfile.TemporaryDirectory(prefix="nilbuild replay ") as folder:
        root = Path(folder).resolve()
        builder = tools.builder
        if sys.platform.startswith("linux"):
            # A native replay must work without an interpreter beside the
            # builder or on PATH. VM invocations use an explicit override.
            builder = root / tools.builder.name
            shutil.copy2(tools.builder, builder)
            tools.tester = Path(shutil.copy2(tools.tester, root))
            env["PATH"] = os.pathsep.join(part for part in env["PATH"].split(os.pathsep)
                                         if not (Path(part) / "nilinterpreter").is_file())
        (root / "nil.project.json").write_text(json.dumps(
            dict(schema="nil.project.v1", name="sample", entry="main.ny")), encoding="utf-8")
        (root / "main.ny").write_text('''@intrinsic("time.now")
fn clock() -> i64
end fn
@service("shop.price")
fn price(value: i64) -> i64
    return value
end fn
@test_provider("shop.price")
fn fake_price(value: i64) -> i64
    return value + 10
end fn
@service("shop.fee")
fn fee(value: i64) -> i64
    return value
end fn
@test_provider("shop.fee")
fn fake_fee(value: i64) -> i64
    return value + 1
end fn
@test
@generate(20)
fn passes(x: i64) -> void
    assert.less_than(x, 20)
end fn
@test
@generate(20)
fn fails(x: i64) -> void
    println(price(fee(clock())))
    assert.less_than(x, 0)
end fn
''', encoding="utf-8")

        def run(*args, status):
            result = subprocess.run([builder, *args], cwd=root, env=env, timeout=120,
                                    stdin=subprocess.DEVNULL, capture_output=True, text=True)
            assert result.returncode == status, result
            return result

        common = ["test", "--tester", tools.tester, "--compiler", tools.compiler, "--format", "json"]
        controls = ["--seed", "137", "--trials", "3", "--clock-ms", "42", "--no-shrink"]
        for route in (["vm", "native"] if tools.llvm == "ON" else ["vm"]):
            runner = common + (["--interpreter", tools.interpreter] if route == "vm" else [])
            result = run(*runner, "--target", route, *controls, status=1)
            report = json.loads(result.stdout)
            cases = {case["name"]: case for case in report["tests"]}
            assert cases["passes"]["property"]["trialsRun"] == 3, report
            failure = cases["fails"]["property"]
            assert failure["seed"] == 137 and failure["shrinkAttempts"] == 0, report
            assert cases["fails"]["stdout"] == "42\n" and report["clockMs"] == "42", report
            replay = ["--replay", failure["replay"]]
            repeated = json.loads(run(*runner, *replay, status=1).stdout)
            case, = repeated["tests"]
            assert case["id"] == cases["fails"]["id"] and case["route"] == route, repeated
            assert case["property"]["inputs"] == failure["inputs"], repeated
            assert case["stdout"] == "42\n" and repeated["clockMs"] == "42", repeated
            assert failure["replay"].startswith("np1.") and "providers" not in repeated, repeated
            assert "serviceReport" not in case, repeated

            selected = json.loads(run(*runner, "--target", route, *controls, "--services",
                                      "--provider", "shop.price", "--provider", "shop.fee",
                                      "--filter", "fails", status=1).stdout)
            trial, = selected["tests"]
            assert selected["providers"] == ["shop.fee", "shop.price"], selected
            assert trial["stdout"] == "53\n", selected
            reached = {row["name"] for row in trial["serviceReport"]["services"]}
            assert {"time.now", "shop.price", "shop.fee"} <= reached, selected
            token = trial["property"]["replay"]
            assert token.startswith("np2.") and token.endswith(":shop.fee,shop.price"), selected
            played = json.loads(run(*runner, "--services", "--replay", token, status=1).stdout)
            replayed, = played["tests"]
            assert replayed["stdout"] == "53\n" and replayed["route"] == route, played
            assert played["providers"] == selected["providers"] and played["clockMs"] == "42", played
            assert replayed["property"]["replay"] == token, played
            assert replayed["serviceReport"] == trial["serviceReport"], played

        for extra in (["--target", "vm"], ["--filter", "fails"], ["--test-id", case["id"]],
                      ["--seed", "0"], ["--trials", "1"], ["--clock-ms", "0"], ["--no-shrink"],
                      ["--provider", "shop.fee"]):
            assert "--replay" in run("test", *extra, *replay, status=2).stderr
        for flag in (["--seed", "1"], ["--trials", "2"], ["--clock-ms", "3"], ["--no-shrink"], replay,
                     ["--provider", "shop.fee"], ["--services"]):
            assert "requires test" in run("build", *flag, status=2).stderr
        # Invalid values must reach niltest and retain its structured diagnostic.
        invalid = run(*common, "--target", "native", "--trials", "0", status=2)
        assert invalid.stdout and "trials" in json.loads(invalid.stdout)["errors"][0], invalid


if __name__ == "__main__":
    main()
