CC ?= cc
CFLAGS ?= -O2 -Wall -Wextra
SDL_CFLAGS := $(shell pkg-config --cflags sdl2 SDL2_image)
SDL_LIBS := $(shell pkg-config --libs sdl2 SDL2_image)

md_emu: frontend/main.c unity.c
	$(CC) $(CFLAGS) $(SDL_CFLAGS) -o $@ frontend/main.c unity.c $(SDL_LIBS)

clean:
	rm -f md_emu megadrive
