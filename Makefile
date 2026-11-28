# On Windows (MSYS2/MinGW):  make
# Cross-compiling from Linux: make PREFIX=x86_64-w64-mingw32-
#   oddl.exe  = windowed app (also accepts command-line options)
#   oddlc.exe = console build of the same code, for scripts
PREFIX  ?=
CC       = $(PREFIX)gcc
WINDRES  = $(PREFIX)windres
CFLAGS  ?= -O2 -Wall -Wextra -std=c11
LIBS     = -lwininet -lcomctl32 -lshlwapi -lshell32 -lole32 -lcomdlg32 -lcrypt32 -lgdi32 -luser32

all: oddl.exe oddlc.exe

oddl.exe: oddl.c app.res.o
	$(CC) $(CFLAGS) -mwindows -static-libgcc -o $@ oddl.c app.res.o $(LIBS)

oddlc.exe: oddl.c app.res.o
	$(CC) $(CFLAGS) -DODDL_CONSOLE -mconsole -static-libgcc -o $@ oddl.c app.res.o $(LIBS)

app.res.o: app.rc app.manifest app.ico
	$(WINDRES) app.rc -O coff -o $@

clean:
	rm -f oddl.exe oddlc.exe app.res.o
