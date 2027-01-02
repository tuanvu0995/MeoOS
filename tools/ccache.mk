# Compiler cache for the C code (docs/development/build.md, "Compiler cache"). Used only when ccache is installed; without it
# the compiler runs exactly as before. CCACHE= turns it off for one build.
# Two flags let checkouts in different directories share results: -fdebug-prefix-map records the compile
# directory as "." in the debug information, -fno-working-directory keeps it out of the preprocessed source
# that ccache hashes. The image that runs is the same with and without them.
CCACHE ?= $(shell command -v ccache 2>/dev/null)
ifneq ($(CCACHE),)
CC := $(CCACHE) $(CC) -fdebug-prefix-map=$(CURDIR)=. -fno-working-directory
endif
