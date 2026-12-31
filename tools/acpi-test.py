#!/usr/bin/env python3
"""Build soc/qemu-pc/acpi_tables.c for this computer and run it on good and damaged tables (tools/acpi-test.c)."""
import os, subprocess, sys, tempfile
import hostsdk  # noqa: F401  (SDKROOT on macOS)

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))

with tempfile.TemporaryDirectory() as tmp:
    exe = os.path.join(tmp, "acpi-test")
    subprocess.run([os.environ.get("HOSTCC", "cc"), "-std=c11", "-Wall", "-Wextra", "-Wno-unused-parameter", "-g",
                    "-fsanitize=address,undefined", "-I", os.path.join(ROOT, "soc/qemu-pc"), "-o", exe,
                    os.path.join(ROOT, "tools/acpi-test.c"), os.path.join(ROOT, "soc/qemu-pc/acpi_tables.c")], check=True)
    sys.exit(subprocess.run([exe]).returncode)
