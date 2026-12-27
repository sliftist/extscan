extscan: extscan.c
	$(CC) -O2 -Wall -pthread -static -o $@ $<
