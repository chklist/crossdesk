#!/usr/bin/env python3
"""Allow releases only for existing tags on commits successfully built on main."""

import argparse
import datetime
import os
import re
import subprocess
import sys


CLIENT = r"v(?P<base>[0-9]+\.[0-9]+\.[0-9]+)"
DATE = r"-(?P<date>[0-9]{8})"
DESKTOP = CLIENT + r"(?:-[1-9][0-9]{0,3})?" + DATE
MOBILE = r"(?P<platform>ios|android)-" + CLIENT + DATE


def parse_tag(kind, tag):
    if kind in ("cli", "mcp"):
        # The npm release scripts also check the exact package version and registry.
        if not re.fullmatch(rf"{kind}-v[0-9]+\.[0-9]+\.[0-9]+(?:-[0-9A-Za-z.-]+)?", tag):
            raise ValueError(f"Expected a {kind}-vVERSION tag")
        return {}

    patterns = {"desktop": [DESKTOP], "mobile": [MOBILE], "manifest": [DESKTOP, MOBILE]}
    for pattern in patterns[kind]:
        match = re.fullmatch(pattern, tag)
        if match:
            datetime.datetime.strptime(match["date"], "%Y%m%d")
            return match.groupdict()
    raise ValueError(f"Invalid {kind} tag. Use vX.Y.Z-YYYYMMDD or vX.Y.Z-N-YYYYMMDD "
                     "for desktop, ios-vX.Y.Z-YYYYMMDD or android-vX.Y.Z-YYYYMMDD for mobile")


def output(*args):
    return subprocess.check_output(args, text=True).strip()


def verify_source(tag, expected_sha, workflow):
    sha = output("git", "rev-parse", "--verify", f"refs/tags/{tag}^{{commit}}")
    if expected_sha and sha != expected_sha:
        raise ValueError("The release tag no longer points to the triggering commit")
    if subprocess.run(["git", "merge-base", "--is-ancestor", sha, "refs/remotes/origin/main"]).returncode:
        raise ValueError(f"{tag} must point to a commit merged into main")
    # An ancestor can also be an intermediate dev commit. Require the exact
    # commit to have passed a main push build, not a PR, tag or manual run.
    endpoint = (f"repos/{os.environ['GITHUB_REPOSITORY']}/actions/workflows/{workflow}/runs"
                f"?branch=main&event=push&head_sha={sha}&status=success&per_page=1")
    if int(output("gh", "api", endpoint, "--jq", ".total_count")) < 1:
        raise ValueError(f"No successful main push run of {workflow} for {sha}. "
                         "Wait for the main build to pass and re-run this workflow.")
    return sha


def verify(kind):
    ref = os.environ["GITHUB_REF"]
    if kind in ("mobile", "manifest") and os.environ["GITHUB_EVENT_NAME"] == "workflow_dispatch":
        if ref != "refs/heads/main":
            raise ValueError("Manual publication of an existing tag must run from main")
        tag = os.environ["SOURCE_TAG"]
        expected_sha = None
    else:
        if not ref.startswith("refs/tags/"):
            raise ValueError("Publication requires a version tag")
        tag = ref.removeprefix("refs/tags/")
        expected_sha = os.environ["GITHUB_SHA"]

    fields = parse_tag(kind, tag)
    workflow = f"build-{kind}.yml" if kind in ("cli", "mcp") else "build.yml"
    sha = verify_source(tag, expected_sha, workflow)
    if kind == "desktop":
        version = output(sys.executable, "scripts/version.py", "show", "client", "--field", "version")
        if fields["base"] != version:
            raise ValueError(f"Release tag {tag} does not match the client version {version}")

    print(f"Verified {tag} at {sha} on main")
    with open(os.environ["GITHUB_OUTPUT"], "a", encoding="utf-8") as stream:
        stream.write(f"tag={tag}\nsha={sha}\n")
        if kind == "mobile":
            stream.write(f"platform={fields['platform']}\nversion={tag.split('-', 1)[1]}\n")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("kind", choices=("desktop", "mobile", "cli", "mcp", "manifest"))
    try:
        verify(parser.parse_args().kind)
    except (ValueError, subprocess.CalledProcessError) as error:
        sys.exit(f"Release verification failed: {error}")
