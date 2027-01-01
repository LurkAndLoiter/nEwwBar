DEBUG ?= 0

CFLAGS = -Wall -Wextra -Wpedantic -g

ifeq ($(DEBUG), 1)
    CFLAGS += -DDEBUG
endif

CC=gcc $(CFLAGS)

all: app_list audio_in audio_out bluetooth_adapter bluetooth_connect bluetooth_devices date_simple mpris_fetch mpris_position network_monitor workspace_focus workspace_list run

app_list: src/app_list.c
	$(CC) -o bin/app_list src/app_list.c `pkg-config --cflags --libs gtk4 gio-2.0 json-glib-1.0`

audio_in: src/audio_in.c
	$(CC) -o bin/audio_in src/audio_in.c src/json.c `pkg-config --libs libpulse`

audio_out: src/audio_out.c
	$(CC) -o bin/audio_out src/audio_out.c src/json.c `pkg-config --libs libpulse`

bluetooth_adapter: src/bluetooth_adapter.c
	$(CC) -o bin/bluetooth_adapter src/bluetooth_adapter.c `pkg-config --cflags --libs glib-2.0 gio-2.0 json-glib-1.0`

bluetooth_connect: src/bluetooth_connect.c
	$(CC) -o bin/bluetooth_connect src/bluetooth_connect.c -ldbus-1 `pkg-config --cflags --libs dbus-1`

bluetooth_devices: src/bluetooth_devices.c
	$(CC) -o bin/bluetooth_devices src/bluetooth_devices.c `pkg-config --cflags --libs dbus-1`

date_simple: src/date_simple.c
	$(CC) -o bin/date_simple src/date_simple.c

mpris_fetch: src/mpris_fetch.c
	$(CC) -o bin/mpris_fetch src/mpris_fetch.c src/json.c `pkg-config --cflags json-glib-1.0 --libs glib-2.0 playerctl libpulse libpulse-mainloop-glib dbus-1`

mpris_position: src/mpris_position.c
	$(CC) -o bin/mpris_position src/mpris_position.c src/json.c `pkg-config --cflags --libs playerctl`

network_monitor: src/network_monitor.c
	$(CC) -o bin/network_monitor src/network_monitor.c `pkg-config --cflags --libs gio-2.0`

workspace_focus: src/workspace_focus.c
	$(CC) -o bin/workspace_focus src/workspace_focus.c

workspace_list: src/workspace_list.c
	$(CC) -o bin/workspace_list src/workspace_list.c

run:
	./scripts/svgBuilder.sh

clean:
	[ -f bin/app_list ] && rm bin/app_list || true
	[ -f bin/audio_in ] && rm bin/audio_in || true
	[ -f bin/audio_out ] && rm bin/audio_out || true
	[ -f bin/bluetooth_adapter ] && rm bin/bluetooth_adapter || true
	[ -f bin/bluetooth_connect ] && rm bin/bluetooth_connect || true
	[ -f bin/bluetooth_devices ] && rm bin/bluetooth_devices || true
	[ -f bin/date_simple ] && rm bin/date_simple || true
	[ -f bin/mpris_fetch ] && rm bin/mpris_fetch || true
	[ -f bin/mpris_position ] && rm bin/mpris_position || true
	[ -f bin/network_monitor ] && rm bin/network_monitor || true
	[ -f bin/workspace_focus ] && rm bin/workspace_focus || true
	[ -f bin/workspace_list ] && rm bin/workspace_list || true
