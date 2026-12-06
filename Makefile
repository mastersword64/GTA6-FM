SDK     ?= $(PS5_PAYLOAD_SDK)
ifeq ($(SDK),)
SDK     := /home/sam/PS5_PayloadSDK
endif
CC      := $(SDK)/bin/prospero-clang
CFLAGS  := -target x86_64-sie-ps5 -O2 -Wall -Wextra -Wno-unused-parameter

OUT     := gta6fm.elf

.PHONY: all clean

all: $(OUT)

# 1. Build overlay ELF (injected into SceShellUI for Now Playing display)
src/svc/shellui_overlay.elf: src/svc/shellui_overlay.c src/svc/shellui_overlay.h
	$(CC) $(CFLAGS) -fPIC -nostartfiles -Wl,-e,_start \
		-o $@ $< -lkernel_sys -lmonosgen-2.0

# 2. Build radio service ELF (speaker output + overlay)
src/svc/radio_svc.elf: src/svc/radio_svc.c src/svc/shellui_inject.c src/svc/overlay_elf.S src/svc/shellui_overlay.elf
	cd src/svc && $(CC) $(CFLAGS) -o radio_svc.elf \
		radio_svc.c shellui_inject.c overlay_elf.S \
		-lkernel_sys -lpthread

# 3. Build main radio player ELF (embeds the service ELF)
$(OUT): src/player/radio.c src/player/decoders.c src/player/stream.c src/player/game.c \
        src/player/gpu_overlay.c src/player/cover_art.c src/player/jellyfin.c src/player/passthru.c src/player/kwrap.c src/player/wheel_art.c \
        src/svc/svc_inject.c src/svc/radio_svc.elf
	$(CC) $(CFLAGS) \
		-Isrc/player -Isrc/svc -Isrc/third_party \
		-DVR_SVC_ELF='"src/svc/radio_svc.elf"' \
		-o $@ \
		src/player/radio.c src/player/decoders.c src/player/stream.c src/player/game.c \
		src/player/gpu_overlay.c src/player/cover_art.c src/player/jellyfin.c src/player/passthru.c src/player/kwrap.c src/player/wheel_art.c \
		src/svc/svc_inject.c \
		-Wl,--wrap=kernel_copyin,--wrap=kernel_copyout,--wrap=kernel_proc_copyin,--wrap=kernel_proc_copyout,--wrap=kernel_getlong,--wrap=kernel_get_proc \
		-lkernel_sys -lpthread -lkernel

HAIR_SCAN := hair_scan.elf
# 4. Build hair scanner tool (standalone, for ped structure research)
$(HAIR_SCAN): src/tools/hair_scan.c
	$(CC) $(CFLAGS) -o $@ $< -lkernel_sys -lkernel

.PHONY: hair
hair: $(HAIR_SCAN)

.PHONY: send-hair
send-hair: $(HAIR_SCAN)
	@echo "Sending $(HAIR_SCAN) to $(PS5_IP):$(PS5_PORT)..."
	@python3 -c "\
import socket; \
f=open('$(HAIR_SCAN)','rb'); d=f.read(); f.close(); \
s=socket.socket(socket.AF_INET,socket.SOCK_STREAM); \
s.settimeout(10); s.connect(('$(PS5_IP)',$(PS5_PORT))); \
s.sendall(d); s.shutdown(socket.SHUT_WR); \
print(f'Sent {len(d)} bytes to $(PS5_IP):$(PS5_PORT)'); \
s.close()"

clean:
	rm -f $(OUT) $(HAIR_SCAN) src/svc/shellui_overlay.elf src/svc/radio_svc.elf

# Send to PS5 (set PS5_IP, default 10.0.0.196, port 9021)
PS5_IP  ?= 10.0.0.196
PS5_PORT ?= 9021

.PHONY: send
send: $(OUT)
	@echo "Sending $(OUT) to $(PS5_IP):$(PS5_PORT)..."
	@python3 -c "\
import socket; \
f=open('$(OUT)','rb'); d=f.read(); f.close(); \
s=socket.socket(socket.AF_INET,socket.SOCK_STREAM); \
s.settimeout(10); s.connect(('$(PS5_IP)',$(PS5_PORT))); \
s.sendall(d); s.shutdown(socket.SHUT_WR); \
print(f'Sent {len(d)} bytes to $(PS5_IP):$(PS5_PORT)'); \
s.close()"
