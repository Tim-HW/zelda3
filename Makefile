TARGET_EXEC:=zelda3
SRCS:=$(wildcard src/*.c snes/*.c) third_party/gl_core/gl_core_3_1.c third_party/opus-1.3.1-stripped/opus_decoder_amalgam.c
OBJS:=$(SRCS:%.c=%.o)
DEPS:=$(OBJS:%.o=%.d)
PYTHON:=/usr/bin/env python3
CFLAGS:=$(if $(CFLAGS),$(CFLAGS),-O2 -Werror) -I .
CFLAGS:=${CFLAGS} $(shell sdl2-config --cflags) -DSYSTEM_VOLUME_MIXER_AVAILABLE=0
# Track header dependencies, so editing a .h rebuilds the objects that include it.
CFLAGS+=-MMD -MP

ifeq (${OS},Windows_NT)
    WINDRES:=windres
    RES:=zelda3.res
    SDLFLAGS:=-Wl,-Bstatic $(shell sdl2-config --static-libs)
else
    SDLFLAGS:=$(shell sdl2-config --libs) -lm
endif

.PHONY: all clean clean_obj clean_gen test

all: $(TARGET_EXEC) zelda3_assets.dat
$(TARGET_EXEC): $(OBJS) $(RES)
	$(CC) $^ -o $@ $(LDFLAGS) $(SDLFLAGS)
%.o : %.c
	$(CC) -c $(CFLAGS) $< -o $@

$(RES): src/platform/win32/zelda3.rc
	@echo "Generating Windows resources"
	@$(WINDRES) $< -O coff -o $@

# Unit tests: small programs that link only the code they test. make test builds and runs them.
TESTS:=tests/test_height25d tests/test_config
test: $(TESTS)
	@for t in $(TESTS); do echo "== $$t"; ./$$t || exit 1; done
tests/test_height25d: tests/test_height25d.c src/opengl25d_height.o
	$(CC) $(CFLAGS) $^ -o $@ -lm
tests/test_config: tests/test_config.c src/config.o src/util.o
	$(CC) $(CFLAGS) $^ -o $@ $(SDLFLAGS)

zelda3_assets.dat:
	@echo "Extracting game resources"
	$(PYTHON) assets/restool.py --extract-from-rom

clean: clean_obj clean_gen
clean_obj:
	@$(RM) $(OBJS) $(DEPS) $(TARGET_EXEC) $(TESTS) $(TESTS:%=%.d)
clean_gen:
	@$(RM) $(RES) zelda3_assets.dat assets/zelda3_assets.dat assets/*.txt tables/*.png assets/sprites/*.png assets/*.yaml
	@rm -rf assets/__pycache__ assets/dungeon assets/img assets/overworld assets/sound

-include $(DEPS)
