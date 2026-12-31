# macOS: the SDK for programs built for the build machine (tools/hostsdk.sh). Exported, so that the makes,
# cargo and scripts started from here get it too. SDKROOT=... on the make command line still wins.
ifeq ($(shell uname -s),Darwin)
HOSTSDK := $(shell . $(dir $(lastword $(MAKEFILE_LIST)))hostsdk.sh; echo "$$SDKROOT")
ifneq ($(HOSTSDK),)
SDKROOT := $(HOSTSDK)
export SDKROOT
endif
endif
