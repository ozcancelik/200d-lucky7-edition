#!/usr/bin/env python3

import os
import argparse
import sys
import subprocess
import shutil


REPO = "github.com/ozcancelik/200d-lucky7-edition"


def main():
    args = parse_args()
    commit = ""
    if shutil.which("git"):
        # empty without a commit, for example in a downloaded copy
        result = subprocess.run(["git", "rev-parse", "--short", "HEAD"], stdout=subprocess.PIPE, stderr=subprocess.DEVNULL)
        if result.returncode == 0:
            commit = " " + result.stdout.strip().decode("utf8")
    print(REPO + commit, end='')


def parse_args():
    description = """
    Used during ML build to get git summary information,
    for use in version.c.  ML can display this info to the user.
    Similar info to "hg id".
    """

    parser = argparse.ArgumentParser(description=description)
    args = parser.parse_args()
    return args


if __name__ == "__main__":
    main()
