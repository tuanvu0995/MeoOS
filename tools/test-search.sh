#!/bin/sh
# Host tests of the quick search core (docs/ui/search.md).
set -e
cd "$(dirname "$0")/.."
. tools/hostsdk.sh
cargo test --manifest-path rust/textfold/Cargo.toml
cargo test --manifest-path rust/searchcore/Cargo.toml
