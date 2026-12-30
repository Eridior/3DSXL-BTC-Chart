include $(DEVKITARM)/3ds_rules

CTRULIB ?= $(DEVKITPRO)/libctru
PORTLIBS_3DS := $(DEVKITPRO)/portlibs/3ds
ARCH := -march=armv6k -mtune=mpcore -mfloat-abi=hard -mtp=soft
CFLAGS := -Wall -O2 -ffunction-sections $(ARCH) -D__3DS__ -I$(CTRULIB)/include -I$(PORTLIBS_3DS)/include
LIBS := -lcitro2d -lcitro3d -lcurl -lmbedtls -lmbedx509 -lmbedcrypto -lz -ljansson -lctru -lm

all: btc-ticker.3dsx

btc-ticker.elf: main.c data.c data.h
	$(CC) $(CFLAGS) -specs=3dsx.specs main.c data.c -o $@ -L$(PORTLIBS_3DS)/lib -L$(CTRULIB)/lib $(LIBS)

btc-ticker.3dsx: btc-ticker.elf
	smdhtool --create "BTC Ticker" "Bitcoin price chart" "Homebrew" $(CTRULIB)/default_icon.png btc-ticker.smdh
	3dsxtool $< $@ --smdh=btc-ticker.smdh --romfs=romfs
