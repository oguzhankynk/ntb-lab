# segtool is linked statically: the test guests have no C library.
CFLAGS ?= -O2 -Wall -Wextra

segtool: segtool.c ../include/uapi/linux/ntb_seg.h
	$(CC) $(CFLAGS) -static -o $@ segtool.c

clean:
	rm -f segtool
