# Build the codelab programs for QNX 8.0 x86_64. In bash: source ~/qnx800/qnxsdp-env.sh && make
CC = qcc -Vgcc_ntox86_64
CFLAGS = -std=gnu11 -Wall -Wextra -O2

all: 01_find 02_echo 03_irq

01_find: 01_find.c
	$(CC) $(CFLAGS) -o $@ $< -lpci

02_echo: 02_echo.c codelab.h
	$(CC) $(CFLAGS) -o $@ $< -lpci

03_irq: 03_irq.c 02_echo.c codelab.h
	$(CC) $(CFLAGS) -o $@ $< -lpci

clean:
	rm -f 01_find 02_echo 03_irq

.PHONY: all clean
