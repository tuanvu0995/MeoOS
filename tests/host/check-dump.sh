#!/bin/sh
# What a register dump build (IGD_DUMP=1) takes from drivers/intel/ must not be able to write to the machine.
# Usage: check-dump.sh <cc> <repository root> <output directory>
set -eu
cc=$1 root=$2 out=$3
cflags="-std=gnu11 -Istubs/glue -I$root/sdk/include -I$root/include -I$root/drivers/intel -DIGD_DUMP=1"

$cc $cflags -c "$root/drivers/intel/igd_dump.c" -o "$out/igd_dump.check.o"
symbols=$(nm "$out/igd_dump.check.o")

# Functions that write configuration space, BARs or DMA memory, and everything of the driver that writes
banned='pci_cfg_w(8|16|32)|pci_enable|pci_bar|pci_map_bar|pci_irq_request|dma_alloc'
banned="$banned|mmio_write(8|16|32)|igd_attach|igd_ggtt_map|igd_present|igd_cursor_[a-z]+|igd_irq[a-z_]*"
if echo "$symbols" | grep -E " U _?($banned)\$"; then
    echo "check-dump: the register dump refers to a function that writes (above)" >&2
    exit 1
fi
echo "$symbols" | grep -Eq " T _?intel_igd_open\$" || { echo "check-dump: no intel_igd_open in the dump" >&2; exit 1; }

# The driver stops a dump build that lists it
for f in igd.c igd_c3os.c igd_gen12.c igd_gen8.c; do
    if $cc $cflags -c "$root/drivers/intel/$f" -o "$out/refused.check.o" 2>"$out/refused.check.log"; then
        echo "check-dump: $f compiles in a dump build" >&2
        exit 1
    fi
    grep -q "register dump build" "$out/refused.check.log" || { cat "$out/refused.check.log" >&2; exit 1; }
done
echo "check-dump: ok"
