# Deadline Guardian - build with QNX SDP 8.0
#   source <sdp>/qnxsdp-env.sh && make
CC = qcc
CFLAGS = -Vgcc_ntox86_64 -O2 -Wall -Wextra
LDLIBS = -lm

deadline_guardian: deadline_guardian.c
	$(CC) $(CFLAGS) -o $@ $< $(LDLIBS)

clean:
	rm -f deadline_guardian
