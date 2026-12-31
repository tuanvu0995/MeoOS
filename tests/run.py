#!/usr/bin/env python3
"""Run the MeoOS test suite against an already built test image. Usually started by tests/run.sh."""
import os
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from c3test.runner import main  # noqa: E402

sys.exit(main())
