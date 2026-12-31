#!/usr/bin/env python3
"""Rebuild this directory from the Opus repository: the files the fixed-point decoder needs, unmodified.

    python3 third_party/opus/vendor.py

Needs git. The release tag is cloned from github.com/xiph/opus into a temporary directory and must be the commit
named below. SOURCES is the list of files the linker
takes for opus_decoder_init/opus_decode; HEADERS is what they include. To move to a new version: change VERSION and
COMMIT, run this script, add what the compiler or the linker of rust/audiodec then misses, and run its tests.
"""
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

VERSION = "v1.6.1"
COMMIT = "22244de5a79bd1d6d623c32e72bf1954b56235be"
REPOSITORY = "https://github.com/xiph/opus"
HERE = Path(__file__).resolve().parent
SOURCES = {
    "celt": """bands celt celt_decoder celt_lpc cwrs entcode entdec entenc kiss_fft laplace mathops mdct modes pitch
        quant_bands rate vq""",
    "silk": """CNG LPC_analysis_filter LPC_fit LPC_inv_pred_gain NLSF2A NLSF_decode NLSF_stabilize NLSF_unpack PLC
        bwexpander bwexpander_32 code_signs dec_API decode_core decode_frame decode_indices decode_parameters
        decode_pitch decode_pulses decoder_set_fs gain_quant init_decoder lin2log log2lin pitch_est_tables resampler
        resampler_private_AR2 resampler_private_IIR_FIR resampler_private_down_FIR resampler_private_up2_HQ
        resampler_rom shell_coder sort stereo_MS_to_LR stereo_decode_pred sum_sqr_shift table_LSF_cos tables_LTP
        tables_NLSF_CB_NB_MB tables_NLSF_CB_WB tables_gain tables_other tables_pitch_lag tables_pulses_per_block""",
    "src": "extensions opus opus_decoder",
}
HEADERS = {
    "include": "opus opus_custom opus_defines opus_types",
    "celt": """_kiss_fft_guts arch bands celt celt_lpc cpu_support cwrs ecintrin entcode entdec entenc fixed_generic
        float_cast kiss_fft laplace mathops mdct mfrngcod modes os_support pitch quant_bands rate stack_alloc
        static_modes_fixed vq""",
    "silk": """API Inlines MacroCount MacroDebug PLC SigProc_FIX control debug define errors macros main
        pitch_est_defines resampler_private resampler_rom resampler_structs structs tables typedef""",
    "src": "opus_private",
}


def main():
    wanted = ["COPYING"]
    wanted += [f"{d}/{n}.c" for d, names in SOURCES.items() for n in names.split()]
    wanted += [f"{d}/{n}.h" for d, names in HEADERS.items() for n in names.split()]
    with tempfile.TemporaryDirectory() as tmp:
        subprocess.run(["git", "clone", "-q", "-c", "advice.detachedHead=false", "--depth", "1", "--branch", VERSION,
                        REPOSITORY, tmp], check=True)
        commit = subprocess.run(["git", "-C", tmp, "rev-parse", "HEAD"], check=True, capture_output=True, text=True)
        if commit.stdout.strip() != COMMIT:
            sys.exit(f"{VERSION} is {commit.stdout.strip()}, expected {COMMIT}")
        for d in {*SOURCES, *HEADERS}:
            shutil.rmtree(HERE / d, ignore_errors=True)
        for path in wanted:
            target = HERE / path
            target.parent.mkdir(parents=True, exist_ok=True)
            shutil.copyfile(Path(tmp) / path, target)
    print(f"{len(wanted)} files")


if __name__ == "__main__":
    main()
