# Makefile - Menedżer partycji OpenBSD 0.5.0
#
# Zgodny z make(1) OpenBSD (bmake) i z GNU make.
#
# Cele:
#    all     - buduje bin/openbsd-partition-manager
#    test    - testy jednostkowe, audyt źródeł, test GUI na DISPLAY (domyślnie :99)
#    clean  - usuwa artefakty budowania i testów
#
# Wymagania: clang, make, pkg-config, gtk+-3.0, cairo.
# Nagłówki zależności są dołączane przez -isystem, aby -Werror obejmował
# wyłącznie kod projektu.

CC		= clang
PKGS		= gtk+-3.0 cairo
PKG_CFLAGS_RAW	!= pkg-config --cflags $(PKGS)
PKG_CFLAGS	= $(PKG_CFLAGS_RAW:S/-I/-isystem /g)
PKG_LIBS	!= pkg-config --libs $(PKGS)
CAIRO_CFLAGS_RAW != pkg-config --cflags cairo
CAIRO_CFLAGS	= $(CAIRO_CFLAGS_RAW:S/-I/-isystem /g)
CAIRO_LIBS	!= pkg-config --libs cairo

CSTD		= -std=c11
WARN		= -Wall -Wextra -Wpedantic -Wshadow -Wstrict-prototypes \
		  -Wmissing-prototypes
OPT		?= -O2 -g
CFLAGS		?= $(OPT)
ALL_CFLAGS	= $(CSTD) $(WARN) -Werror $(CFLAGS) $(PKG_CFLAGS) -Iinclude
LDLIBS		= $(PKG_LIBS) -lm -lutil -pthread

HEADERS		= include/pm_ffs.h include/pm_model.h include/pm_detect.h \
		  include/pm_gui.h include/pm_gui_map.h \
		  include/pm_image.h include/pm_ops.h include/pm_device.h \
		  include/pm_identity.h include/pm_auth.h include/pm_types.h \
		  include/pm_theme.h include/pm_priv.h

MODULES		= ffs main model detect_demo detect_openbsd priv_client image ops \
		  identity pm_auth pm_types pm_theme pm_i18n gui_app gui_map
OBJ		= build/main.o build/model.o build/detect_demo.o \
		  build/detect_openbsd.o build/priv_client.o build/image.o \
		  build/ops.o build/identity.o build/ffs.o build/pm_auth.o \
		  build/pm_types.o build/pm_theme.o build/pm_i18n.o build/gui_app.o \
		  build/gui_map.o

BIN		= bin/openbsd-partition-manager
HELPER		= bin/pm-priv-helper
DEVICE_BIN	= bin/pm-device-backend
TEST_MODEL	= tests/test_model
TEST_DETECT	= tests/test_detect
TEST_PNG	= tests/png_check
TEST_IMAGE	= tests/test_image
TEST_OPS	= tests/test_ops
TEST_DEVICE	= tests/test_device
TEST_DEVICE_NULL = tests/test_device_null
TEST_SCENARIOS	= tests/test_scenarios
TEST_AUTH	= tests/test_auth
TEST_TYPES	= tests/test_types
TEST_I18N	= tests/test_i18n

TEST_PQI	= tests/test_usb_pqi
TEST_PQI_PLAN	= tests/usb_pqi_plan
TEST_PQI_SEED	= tests/usb_pqi_seed

.PHONY: all test usb-test gui-pqi-test gui-linux-ext-test linux-ext-test clean

all: $(BIN) $(HELPER) $(DEVICE_BIN)

.for m in $(MODULES)
build/${m}.o: src/${m}.c $(HEADERS)
	@mkdir -p build
	$(CC) $(ALL_CFLAGS) -DPM_FORMAT_DIR=\"${.CURDIR}/bin\" -c src/${m}.c -o build/${m}.o
.endfor

$(BIN): $(OBJ)
	@mkdir -p bin
	$(CC) $(OBJ) -o $(BIN) $(LDLIBS)

$(HELPER): src/priv_helper.c src/identity.c src/ffs.c include/pm_identity.h
	@mkdir -p bin
	$(CC) $(CSTD) $(WARN) -Werror $(CFLAGS) -Iinclude \
	    src/priv_helper.c src/identity.c src/ffs.c -o $(HELPER)

build/device.o: src/device.c $(HEADERS)
	@mkdir -p build
	$(CC) $(ALL_CFLAGS) -c src/device.c -o build/device.o

build/device_main.o: src/device_main.c $(HEADERS)
	@mkdir -p build
	$(CC) $(ALL_CFLAGS) -c src/device_main.c -o build/device_main.o

$(DEVICE_BIN): build/device_main.o build/device.o build/model.o build/ops.o \
	    build/image.o build/identity.o build/ffs.o build/pm_types.o
	@mkdir -p bin
	$(CC) build/device_main.o build/device.o build/model.o build/ops.o \
	    build/image.o build/identity.o build/ffs.o build/pm_types.o -o $(DEVICE_BIN) -lm

$(TEST_PQI): tests/test_usb_pqi.c build/model.o build/image.o build/ops.o \
	    build/identity.o build/ffs.o build/pm_types.o $(HEADERS)
	$(CC) $(CSTD) $(WARN) -Werror $(CFLAGS) -Iinclude \
	    tests/test_usb_pqi.c build/model.o build/image.o build/ops.o \
	    build/identity.o build/ffs.o build/pm_types.o -o $(TEST_PQI) -lm

# Narzędzie pomocnicze testu vnd (wymaga root tylko w czasie działania).
$(TEST_PQI_PLAN): tests/usb_pqi_plan.c build/model.o build/image.o \
	    build/ops.o build/device.o build/identity.o build/ffs.o build/pm_types.o \
	    $(HEADERS)
	$(CC) $(CSTD) $(WARN) -Werror $(CFLAGS) -Iinclude \
	    tests/usb_pqi_plan.c build/model.o build/image.o build/ops.o \
	    build/device.o build/identity.o build/ffs.o build/pm_types.o -o $(TEST_PQI_PLAN) -lm

# Plan testu rzeczywistego ext2/ext3/ext4 na wolnym vnd.
tests/linux_ext_plan: tests/linux_ext_plan.c build/model.o build/image.o \
	    build/ops.o build/device.o build/identity.o build/ffs.o build/pm_types.o \
	    $(HEADERS)
	$(CC) $(CSTD) $(WARN) -Werror $(CFLAGS) -Iinclude \
	    tests/linux_ext_plan.c build/model.o build/image.o build/ops.o \
	    build/device.o build/identity.o build/ffs.o build/pm_types.o -o tests/linux_ext_plan -lm

# Odtworzenie aktualnego stanu nośnika w obrazie (MBR + pusta etykieta).
$(TEST_PQI_SEED): tests/usb_pqi_seed.c build/model.o build/image.o \
	    build/identity.o build/ffs.o build/pm_types.o $(HEADERS)
	$(CC) $(CSTD) $(WARN) -Werror $(CFLAGS) -Iinclude \
	    tests/usb_pqi_seed.c build/model.o build/image.o \
	    build/identity.o build/ffs.o build/pm_types.o -o $(TEST_PQI_SEED) -lm

$(TEST_MODEL): tests/test_model.c build/model.o build/pm_types.o $(HEADERS)
	$(CC) $(CSTD) $(WARN) -Werror $(CFLAGS) -Iinclude tests/test_model.c \
	    build/model.o build/pm_types.o -o $(TEST_MODEL)

$(TEST_DETECT): tests/test_detect.c build/model.o build/detect_demo.o \
	    build/detect_openbsd.o build/priv_client.o build/identity.o build/ffs.o \
	    build/pm_types.o \
	    $(HEADERS)
	$(CC) $(CSTD) $(WARN) -Werror $(CFLAGS) -Iinclude tests/test_detect.c \
	    build/model.o build/detect_demo.o build/detect_openbsd.o \
	    build/priv_client.o build/identity.o build/ffs.o build/pm_types.o \
	    -o $(TEST_DETECT) -pthread

$(TEST_IMAGE): tests/test_image.c build/model.o build/image.o build/ops.o \
	    build/identity.o build/ffs.o build/pm_types.o $(HEADERS)
	$(CC) $(CSTD) $(WARN) -Werror $(CFLAGS) -Iinclude tests/test_image.c \
	    build/model.o build/image.o build/ops.o build/identity.o build/ffs.o \
	    build/pm_types.o -o $(TEST_IMAGE)

$(TEST_OPS): tests/test_ops.c build/model.o build/image.o build/ops.o \
	    build/identity.o build/ffs.o build/pm_types.o $(HEADERS)
	$(CC) $(CSTD) $(WARN) -Werror $(CFLAGS) -Iinclude tests/test_ops.c \
	    build/model.o build/image.o build/ops.o build/identity.o build/ffs.o \
	    build/pm_types.o -o $(TEST_OPS)

$(TEST_DEVICE): tests/test_device.c build/model.o build/image.o \
	    build/ops.o build/device.o build/identity.o build/ffs.o build/pm_types.o \
	    $(HEADERS)
	$(CC) $(CSTD) $(WARN) -Werror $(CFLAGS) -Iinclude tests/test_device.c \
	    build/model.o build/image.o build/ops.o build/device.o \
	    build/identity.o build/ffs.o build/pm_types.o -o $(TEST_DEVICE) -lm

$(TEST_DEVICE_NULL): tests/test_device_null.c src/device.c $(HEADERS) \
	    build/model.o build/image.o build/ops.o build/identity.o build/ffs.o build/pm_types.o
	$(CC) $(ALL_CFLAGS) tests/test_device_null.c build/model.o build/image.o \
	    build/ops.o build/identity.o build/ffs.o build/pm_types.o -o $(TEST_DEVICE_NULL) -lm

$(TEST_SCENARIOS): tests/test_scenarios.c build/model.o build/image.o \
	    build/ops.o build/identity.o build/ffs.o build/pm_types.o $(HEADERS)
	$(CC) $(CSTD) $(WARN) -Werror $(CFLAGS) -Iinclude \
	    tests/test_scenarios.c build/model.o build/image.o build/ops.o \
	    build/identity.o build/ffs.o build/pm_types.o -o $(TEST_SCENARIOS) -lm

$(TEST_AUTH): tests/test_auth.c build/pm_auth.o include/pm_auth.h
	$(CC) $(CSTD) $(WARN) -Werror $(CFLAGS) -Iinclude \
	    tests/test_auth.c build/pm_auth.o -o $(TEST_AUTH)

$(TEST_TYPES): tests/test_types.c build/pm_types.o include/pm_types.h
	$(CC) $(CSTD) $(WARN) -Werror $(CFLAGS) -Iinclude \
	    tests/test_types.c build/pm_types.o -o $(TEST_TYPES)

$(TEST_I18N): tests/test_i18n.c build/pm_i18n.o build/model.o \
	    build/image.o build/ops.o build/identity.o build/ffs.o \
	    build/pm_types.o include/pm_i18n.h include/pm_ops.h
	$(CC) $(ALL_CFLAGS) tests/test_i18n.c build/pm_i18n.o \
	    build/model.o build/image.o build/ops.o build/identity.o \
	    build/ffs.o build/pm_types.o -o $(TEST_I18N) $(PKG_LIBS)

$(TEST_PNG): tests/png_check.c
	$(CC) $(CSTD) $(WARN) -Werror $(CFLAGS) $(CAIRO_CFLAGS) \
	    tests/png_check.c -o $(TEST_PNG) $(CAIRO_LIBS) -lm

test: all $(TEST_MODEL) $(TEST_DETECT) $(TEST_IMAGE) $(TEST_OPS) \
	    $(TEST_DEVICE) $(TEST_DEVICE_NULL) $(TEST_SCENARIOS) $(TEST_AUTH) $(TEST_TYPES) \
	    $(TEST_I18N) \
	    $(TEST_PNG) $(TEST_PQI)
	@echo "== Testy jednostkowe modelu =="
	./$(TEST_MODEL)
	@echo "== Testy warstwy wykrywania =="
	./$(TEST_DETECT)
	@echo "== Test setgid pomocnika =="
	sh tests/run_helper_setgid_test.sh
	@echo "== Test backendu urządzeń (dynamiczny) =="
	sh tests/run_device_test.sh
	@echo "== Testy geometrii i planowania =="
	./$(TEST_OPS)
	@echo "== Testy backendu obrazów =="
	./$(TEST_IMAGE)
	@echo "== Testy backendu urządzeń =="
	./$(TEST_DEVICE)
	./$(TEST_DEVICE_NULL)
	@echo "== Scenariusze rzeczywistych operacji na obrazach =="
	./$(TEST_SCENARIOS)
	@echo "== Klasyfikacja autoryzacji i wyniku backendu =="
	./$(TEST_AUTH)
	@echo "== Katalog typów partycji i systemów plików =="
	./$(TEST_TYPES)
	@echo "== Interfejs EN/PL =="
	./$(TEST_I18N)
	@echo "== Audyt statyczny źródeł =="
	sh tests/audit_source.sh
	@echo "== Test GUI =="
	sh tests/run_gui_test.sh
	sh tests/run_gui_language_test.sh
	@echo "== Test GUI obrazu (operacje) =="
	sh tests/run_gui_image_test.sh
	@echo "== Test GUI Linux + ext4 (obraz) =="
	sh tests/run_gui_linux_ext_test.sh
	@echo "== Test X11 Forwarding (TCP) =="
	sh tests/run_x11_forward_test.sh
	@echo "== Pełny cykl na obrazie pendrive'a PQI (sd1) =="
	sh tests/usb_pqi_build_image.sh
	./$(TEST_PQI) tests/out/usb-pqi.img
	@echo "== Pełny plan GUI na obrazie PQI (bez urządzeń) =="
	sh tests/run_gui_pqi_test.sh
	@echo "== Wszystkie testy zakończone pomyślnie =="

# Test przygotowawczy USB: odtworzenie realnego nośnika w obrazie i pełny
# cykl DELETE->CREATE->FORMAT->APPLY. Nie dotyka żadnego urządzenia.
usb-test: all $(TEST_PQI) $(TEST_PQI_SEED) $(TEST_PQI_PLAN)
	sh tests/usb_pqi_build_image.sh
	./$(TEST_PQI) tests/out/usb-pqi.img

# Ten sam plan, ale przygotowany przez GUI i wykonany jednym APPLY.
gui-pqi-test: all $(TEST_PQI_SEED)
	sh tests/run_gui_pqi_test.sh

# GUI → kolejka → backend obrazu: partycja Linux + ext4.
gui-linux-ext-test: all $(TEST_PQI_SEED)
	sh tests/run_gui_linux_ext_test.sh

# Rzeczywisty test ext2/ext3/ext4 na wolnym vnd (wymaga hasła doas).
linux-ext-test: all tests/linux_ext_plan
	doas sh tests/linux_ext_vnd_e2e.sh

clean:
	rm -rf build bin $(TEST_MODEL) $(TEST_DETECT) $(TEST_IMAGE) \
	    $(TEST_OPS) $(TEST_DEVICE) $(TEST_DEVICE_NULL) $(TEST_SCENARIOS) $(TEST_AUTH) \
	    $(TEST_TYPES) $(TEST_I18N) $(TEST_PNG) $(TEST_PQI) tests/linux_ext_plan \
	    tests/test_freebsd_grow \
	    tests/out tmp

# Native resize regression; creates only private regular image files.
tests/resize_driver: tests/resize_driver.c build/model.o build/image.o build/ops.o build/identity.o build/ffs.o build/pm_types.o $(HEADERS)
	$(CC) $(CSTD) $(WARN) -Werror $(CFLAGS) -Iinclude tests/resize_driver.c build/model.o build/image.o build/ops.o build/identity.o build/ffs.o build/pm_types.o -o tests/resize_driver

resize-test: tests/resize_driver tests/test_resize_metadata tests/test_resize_gpt tests/test_resize_unveil tests/test_resize_detection tests/test_resize_limits
	./tests/test_resize_unveil
	./tests/test_resize_gpt
	./tests/test_resize_metadata
	./tests/test_resize_detection
	./tests/test_resize_limits
	python3 tests/test_resize.py

tests/test_resize_limits: tests/test_resize_limits.c build/model.o build/ops.o build/image.o build/identity.o build/ffs.o build/pm_types.o $(HEADERS)
	$(CC) $(CSTD) $(WARN) -Werror $(CFLAGS) -Iinclude tests/test_resize_limits.c build/model.o build/ops.o build/image.o build/identity.o build/ffs.o build/pm_types.o -o tests/test_resize_limits

tests/resize_device_plan: tests/resize_device_plan.c build/model.o build/image.o build/ops.o build/device.o build/identity.o build/ffs.o build/pm_types.o $(HEADERS)
	$(CC) $(CSTD) $(WARN) -Werror $(CFLAGS) -Iinclude tests/resize_device_plan.c build/model.o build/image.o build/ops.o build/device.o build/identity.o build/ffs.o build/pm_types.o -o tests/resize_device_plan -lm

tests/test_resize_metadata: tests/test_resize_metadata.c src/priv_client.c build/model.o build/identity.o build/ffs.o build/pm_types.o $(HEADERS)
	$(CC) $(CSTD) $(WARN) -Werror $(CFLAGS) -Iinclude tests/test_resize_metadata.c build/model.o build/identity.o build/ffs.o build/pm_types.o -o tests/test_resize_metadata

.PHONY: resize-test

# Regular-image regression is part of the unprivileged test suite.
test: resize-test

# Full ext data preservation through the real GUI dialog and async APPLY.
resize-gui-test: tests/resize_driver
	sh tests/run_resize_gui_test.sh

.PHONY: resize-gui-test

# Regression for abbreviated fdisk names and GPT identity during resize.
tests/test_resize_gpt: tests/test_resize_gpt.c build/model.o build/image.o build/identity.o build/ffs.o build/pm_types.o $(HEADERS)
	$(CC) $(CSTD) $(WARN) -Werror $(CFLAGS) -Iinclude tests/test_resize_gpt.c build/model.o build/image.o build/identity.o build/ffs.o build/pm_types.o -o tests/test_resize_gpt


# Tool trust checks must work inside the device backend's restricted view.
tests/test_resize_unveil: tests/test_resize_unveil.c build/model.o build/image.o build/identity.o build/ffs.o build/pm_types.o $(HEADERS)
	$(CC) $(CSTD) $(WARN) -Werror $(CFLAGS) -Iinclude tests/test_resize_unveil.c build/model.o build/image.o build/identity.o build/ffs.o build/pm_types.o -o tests/test_resize_unveil


tests/test_resize_detection: tests/test_resize_detection.c build/model.o build/resize_detect_test.o build/ops.o build/image.o build/identity.o build/ffs.o build/pm_types.o $(HEADERS) include/pm_priv.h
	$(CC) $(CSTD) $(WARN) -Werror $(CFLAGS) -Iinclude tests/test_resize_detection.c build/model.o build/resize_detect_test.o build/ops.o build/image.o build/identity.o build/ffs.o build/pm_types.o -o tests/test_resize_detection -pthread

build/resize_detect_test.o: src/detect_openbsd.c $(HEADERS)
	$(CC) $(CSTD) $(WARN) -Werror $(CFLAGS) -Dexecv=pm_resize_test_execv -Iinclude -c src/detect_openbsd.c -o build/resize_detect_test.o


tests/test_reorg_move_ebr: tests/test_reorg_move_ebr.c build/model.o build/image.o build/ops.o build/identity.o build/ffs.o build/pm_types.o $(HEADERS)
	$(CC) $(CSTD) $(WARN) -Werror $(CFLAGS) -Iinclude tests/test_reorg_move_ebr.c build/model.o build/image.o build/ops.o build/identity.o build/ffs.o build/pm_types.o -o tests/test_reorg_move_ebr -lm

move-test: all tests/test_ops tests/test_reorg_move_ebr tests/test_disklabel_move
	./tests/test_ops
	./tests/test_reorg_move_ebr
	./tests/test_disklabel_move

# Map geometry and CREATE selection; only a private regular image is written.
tests/test_gui_map: tests/test_gui_map.c src/gui_map.c build/model.o build/pm_theme.o build/detect_openbsd.o build/priv_client.o build/image.o build/ops.o build/identity.o build/ffs.o build/pm_types.o $(HEADERS)
	$(CC) $(ALL_CFLAGS) tests/test_gui_map.c build/model.o build/pm_theme.o build/detect_openbsd.o build/priv_client.o build/image.o build/ops.o build/identity.o build/ffs.o build/pm_types.o -o tests/test_gui_map $(LDLIBS)

map-test: all tests/test_gui_map tests/test_image
	sh tests/run_map_test.sh

.PHONY: map-test

FFS_TEST_OBJS = build/model.o build/ops.o build/image.o build/device.o build/identity.o build/ffs.o build/pm_types.o

tests/test_ffs_geometry: tests/test_ffs_geometry.c $(FFS_TEST_OBJS) $(HEADERS)
	$(CC) $(ALL_CFLAGS) tests/test_ffs_geometry.c $(FFS_TEST_OBJS) -o tests/test_ffs_geometry -lm

tests/ffs_grow_plan: tests/ffs_grow_plan.c $(FFS_TEST_OBJS) $(HEADERS)
	$(CC) $(ALL_CFLAGS) tests/ffs_grow_plan.c $(FFS_TEST_OBJS) -o tests/ffs_grow_plan -lm

ffs-grow-test: all tests/test_ffs_geometry tests/test_resize_metadata tests/test_resize_limits tests/ffs_grow_plan
	./tests/test_ffs_geometry
	./tests/test_resize_metadata
	./tests/test_resize_limits

.PHONY: ffs-grow-test

# Unprivileged FFS geometry regression; the vnd test is run separately as root.
test: ffs-grow-test

# Real disklabel MOVE is exercised only on a private vnd by the shell test.
tests/disklabel_move_plan: tests/disklabel_move_plan.c $(FFS_TEST_OBJS) $(HEADERS)
	$(CC) $(ALL_CFLAGS) tests/disklabel_move_plan.c $(FFS_TEST_OBJS) -o tests/disklabel_move_plan -lm

tests/test_disklabel_move: tests/test_disklabel_move.c $(FFS_TEST_OBJS) $(HEADERS)
	$(CC) $(ALL_CFLAGS) tests/test_disklabel_move.c $(FFS_TEST_OBJS) -o tests/test_disklabel_move -lm

# Exact free-space geometry after MOVE, including binary disklabel reread.
free-space-test: all tests/test_disklabel_move tests/test_ffs_geometry tests/ffs_grow_plan
	./tests/test_disklabel_move
	./tests/test_ffs_geometry

test: free-space-test

.PHONY: free-space-test

.PHONY: gui-format-test
gui-format-test: $(OBJ) tests/test_gui_formats.c
	@mkdir -p tests/out
	$(CC) $(ALL_CFLAGS) tests/test_gui_formats.c $(OBJ:Nbuild/main.o:Nbuild/gui_app.o) -o tests/out/test_gui_formats $(LDLIBS)
	@export DISPLAY=$${PM_TEST_DISPLAY:-:174}; \
	Xvfb $$DISPLAY -screen 0 1280x800x24 -nolisten tcp >tests/out/format-x.log 2>&1 & pid=$$!; \
	trap 'kill $$pid' EXIT; sleep 1; kill -0 $$pid && tests/out/test_gui_formats


build/pm_i18n.o: src/pm_i18n_catalog.h

tests/test_resize_left: tests/test_resize_left.c build/pm_i18n.o build/model.o build/image.o build/ops.o build/identity.o build/ffs.o build/pm_types.o $(HEADERS)
	$(CC) $(ALL_CFLAGS) tests/test_resize_left.c build/pm_i18n.o build/model.o build/image.o build/ops.o build/identity.o build/ffs.o build/pm_types.o -o tests/test_resize_left $(LDLIBS)

resize-left-test: tests/test_resize_left
	./tests/test_resize_left

test: resize-left-test

.PHONY: resize-left-test

tests/test_bsd_shrink: tests/test_bsd_shrink.c build/model.o build/image.o build/ops.o build/identity.o build/ffs.o build/pm_types.o $(HEADERS)
	$(CC) $(ALL_CFLAGS) tests/test_bsd_shrink.c build/model.o build/image.o build/ops.o build/identity.o build/ffs.o build/pm_types.o -o tests/test_bsd_shrink

build/seed_bsd_ufs: tests/seed_bsd_ufs.c
	$(CC) -O2 -std=c11 -Wall -Wextra -Werror -Ibuild/formats/FreeBSD tests/seed_bsd_ufs.c -o build/seed_bsd_ufs

bsd-shrink-test: tests/test_bsd_shrink build/seed_bsd_ufs
	./tests/test_bsd_shrink

test: bsd-shrink-test

.PHONY: bsd-shrink-test

tests/test_freebsd_grow: tests/test_freebsd_grow.c build/model.o build/image.o build/ops.o build/identity.o build/ffs.o build/pm_types.o $(HEADERS)
	$(CC) $(ALL_CFLAGS) tests/test_freebsd_grow.c build/model.o build/image.o build/ops.o build/identity.o build/ffs.o build/pm_types.o -o tests/test_freebsd_grow -lm

freebsd-grow-test: tests/test_freebsd_grow
	./tests/test_freebsd_grow

test: freebsd-grow-test

.PHONY: freebsd-grow-test
