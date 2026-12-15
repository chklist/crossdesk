"""Exercise the release gate with local Git history and no GitHub access."""

import os
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest
from unittest.mock import Mock, patch

import verify_release as release


class TagTest(unittest.TestCase):
    def test_desktop_dates_and_hotfixes(self):
        for suffix in ("20240229", "1-20240229", "9999-20240229"):
            fields = release.parse_tag("desktop", f"v1.7.8-{suffix}")
            self.assertEqual((fields["base"], fields["date"]), ("1.7.8", "20240229"))
        for suffix in ("20230229", "20261301", "2026121", "0-20261216", "01-20261216",
                       "10000-20261216", "20261216-1", "rc-20261216"):
            with self.subTest(suffix=suffix), self.assertRaises(ValueError):
                release.parse_tag("desktop", f"v1.7.8-{suffix}")

    def test_release_types(self):
        for tag in ("ios-v1.7.8-20261216", "android-v1.7.8-20261216"):
            self.assertEqual(release.parse_tag("mobile", tag), release.parse_tag("manifest", tag))
        for kind, tag in (("desktop", "v1.7.8"), ("mobile", "ios-v1.7.8-1-20261216"),
                          ("manifest", "latest"), ("cli", "mcp-v0.2.0")):
            with self.subTest(tag=tag), self.assertRaises(ValueError):
                release.parse_tag(kind, tag)


def git(*args):
    return subprocess.check_output(["git", *args], text=True).strip()


class ReleaseTest(unittest.TestCase):
    tag = "v1.7.8-1-20261216"
    main = "refs/remotes/origin/main"

    def setUp(self):
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.addCleanup(os.chdir, os.getcwd())
        os.chdir(temp.name)
        self.outputs = Path(temp.name) / "github-output"
        environment = patch.dict(os.environ, clear=True, PATH=os.environ["PATH"], TMPDIR=temp.name,
                                 GIT_CONFIG_NOSYSTEM="1", GIT_CONFIG_GLOBAL=os.devnull,
                                 GITHUB_REPOSITORY="example/crossdesk", GITHUB_EVENT_NAME="push",
                                 GITHUB_REF=f"refs/tags/{self.tag}", GITHUB_OUTPUT=str(self.outputs))
        environment.start()
        self.addCleanup(environment.stop)
        git("init", "-q", "-b", "dev")
        git("config", "user.name", "Test")
        git("config", "user.email", "test@example.invalid")
        git("commit", "-qm", "base", "--allow-empty")
        git("commit", "-qm", "dev change", "--allow-empty")
        git("tag", "-a", self.tag, "-m", "release")
        self.sha = os.environ["GITHUB_SHA"] = git("rev-parse", "HEAD")
        git("update-ref", self.main, self.sha)
        self.gh = Mock(return_value="1")
        commands = patch.object(release, "output", self.command)
        commands.start()
        self.addCleanup(commands.stop)

    def command(self, executable, *args):
        if executable == "git":
            return git(*args)
        if executable == "gh":
            return self.gh(*args)
        self.assertEqual((executable, *args),
                         (sys.executable, "scripts/version.py", "show", "client", "--field", "version"))
        return "1.7.8"

    def test_main_push_does_not_publish(self):
        os.environ["GITHUB_REF"] = "refs/heads/main"
        with self.assertRaisesRegex(ValueError, "version tag"):
            release.verify("desktop")
        self.gh.assert_not_called()

    def test_unmerged_dev(self):
        git("update-ref", self.main, "HEAD^")
        with self.assertRaisesRegex(ValueError, "merged into main"):
            release.verify("desktop")
        self.gh.assert_not_called()

    def test_merged_commit_needs_its_own_successful_main_push(self):
        git("commit", "-qm", "later main commit", "--allow-empty")
        git("update-ref", self.main, "HEAD")
        self.gh.return_value = "0"
        with self.assertRaisesRegex(ValueError, "No successful main push"):
            release.verify("desktop")
        self.gh.assert_called_once_with(
            "api", "repos/example/crossdesk/actions/workflows/build.yml/runs"
            f"?branch=main&event=push&head_sha={self.sha}&status=success&per_page=1",
            "--jq", ".total_count")
        self.assertFalse(self.outputs.exists())

    def test_moved_tag(self):
        git("tag", "-f", self.tag, "HEAD^")
        with self.assertRaisesRegex(ValueError, "triggering commit"):
            release.verify("desktop")
        self.gh.assert_not_called()

    def test_desktop_matches_client_version(self):
        git("tag", "v1.7.9-20261216")
        os.environ["GITHUB_REF"] = "refs/tags/v1.7.9-20261216"
        with self.assertRaisesRegex(ValueError, "client version"):
            release.verify("desktop")
        os.environ["GITHUB_REF"] = f"refs/tags/{self.tag}"
        release.verify("desktop")
        self.assertEqual(self.outputs.read_text(), f"tag={self.tag}\nsha={self.sha}\n")

    def test_manual_publication_rejects_dev(self):
        os.environ.update(GITHUB_EVENT_NAME="workflow_dispatch", GITHUB_REF="refs/heads/dev",
                          SOURCE_TAG="ios-v1.7.8-20261216")
        for kind in ("mobile", "manifest"):
            with self.subTest(kind=kind), self.assertRaisesRegex(ValueError, "run from main"):
                release.verify(kind)
        self.gh.assert_not_called()

    def test_manual_mobile_outputs_use_existing_tag_commit(self):
        tag = "android-v1.7.8-20261216"
        git("tag", tag)
        git("commit", "-qm", "later main commit", "--allow-empty")
        git("update-ref", self.main, "HEAD")
        os.environ.update(GITHUB_EVENT_NAME="workflow_dispatch", GITHUB_REF="refs/heads/main",
                          GITHUB_SHA=git("rev-parse", "HEAD"), SOURCE_TAG=tag)
        release.verify("mobile")
        self.assertEqual(self.outputs.read_text(), f"tag={tag}\nsha={self.sha}\n"
                         "platform=android\nversion=v1.7.8-20261216\n")


if __name__ == "__main__":
    unittest.main()
