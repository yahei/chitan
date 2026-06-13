.POSIX:

vpath %.c src

CFLAGS  = -Wall -D_XOPEN_SOURCE=600 -I/usr/include/freetype2
SRCS    = main.c pane.c term.c line.c font.c util.c
OBJS    = $(SRCS:%.c=obj/%.o)

chitan: $(OBJS)
	$(CC) -o chitan $(OBJS) -lX11 -lXft -lfontconfig

obj/%.o : %.c | obj
	$(CC) $(CFLAGS) -Iinclude -o $@ -c $<

obj:
	mkdir -p obj

main.o: util.h line.h term.h pane.h font.h
pane.o: util.h line.h term.h pane.h font.h
term.o: util.h line.h term.h colors.h
line.o: util.h line.h
font.o: util.h font.h
util.o: util.h

clean:
	rm -f chitan $(OBJS)

release: CC += -O3 -s
release: clean chitan

install: release
	sudo install chitan /usr/local/bin
	tic -x chitan.info

uninstall:
	sudo rm /usr/local/bin/chitan

.PHONY: clean release install uninstall
