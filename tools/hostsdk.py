"""Importing this sets SDKROOT on macOS as tools/hostsdk.sh does, for what the script then builds."""
import os
import subprocess
import sys

if sys.platform == "darwin":
    _script = os.path.join(os.path.dirname(os.path.abspath(__file__)), "hostsdk.sh")
    _sdk = subprocess.run(["sh", "-c", '. "$1"; printf %s "$SDKROOT"', "sh", _script],
                          capture_output=True, text=True).stdout
    if _sdk:
        os.environ["SDKROOT"] = _sdk
