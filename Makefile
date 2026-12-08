# Build for QNX 8.0 x86_64. Source the SDP environment first (in bash):
#   source ~/qnx800/qnxsdp-env.sh && make
CC = qcc -Vgcc_ntox86_64
CFLAGS = -std=c11 -D_QNX_SOURCE -Wall -Wextra -O2 -g
OUT = build

all: $(OUT)/devc-virtio-console $(OUT)/qnx-ga $(OUT)/vport-test

$(OUT)/devc-virtio-console: src/console.c src/virtio.c src/virtio.h | $(OUT)
	$(CC) $(CFLAGS) -o $@ src/console.c src/virtio.c -lpci

$(OUT)/qnx-ga: src/qnx-ga.c | $(OUT)
	$(CC) $(CFLAGS) -o $@ $< -lsocket

$(OUT)/vport-test: tests/vport-test.c | $(OUT)
	$(CC) $(CFLAGS) -o $@ $<

$(OUT):
	mkdir -p $@

clean:
	rm -rf $(OUT)

.PHONY: all clean
