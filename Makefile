# SPDX-License-Identifier: GPL-2.0-only
obj-m += decklink.o
decklink-y := decklink-core.o decklink-video.o decklink-alsa.o

KDIR ?= /lib/modules/$(shell uname -r)/build

all:
	$(MAKE) -C $(KDIR) M=$(CURDIR) modules

clean:
	$(MAKE) -C $(KDIR) M=$(CURDIR) clean
