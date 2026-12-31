# Test installations persist on disk; each test invocation owns a cleaned workspace.
export YENEY_TEST_CACHE ?= $(HOME)/.cache/yeney-test
export TMPDIR ?= /var/tmp
# An explicitly empty caller value disables private-media checks.
export YENEY_LENGTH_FIXTURE_DIR ?= $(shell for directory in "$(HOME)/src/private-fixtures" "$(HOME)/private-fixtures" /mnt/c/HueSyncLXC/private-fixtures; do if test -d "$$directory"; then printf "%s" "$$directory"; break; fi; done)
export LAMPASTREAM_CHECKOUT ?= $(abspath ../LampaStream)

OWN_UPNP_SOURCES = src/upnp/http_server.cpp src/upnp/gena.cpp src/upnp/xml.cpp src/upnp/http.cpp src/upnp/soap.cpp src/upnp/discovery.cpp src/upnp/own_speaker_control.cpp src/upnp/speaker_link.cpp
UPNP_OBJS = $(patsubst src/%.cpp,build/%.o,$(OWN_UPNP_SOURCES)) build/upnp/encoded_buffer.o

QUEUE_ROOM_OBJS = build/queue_room.o build/queue_relay.o build/queue_path.o build/queue_speaker.o build/queue_lms_commands.o build/queue_status.o build/queue_window_relay.o build/queue_native_decoder.o

OBJS = build/speaker_websocket.o build/volume_control.o $(QUEUE_ROOM_OBJS) build/core_queue_sink.o build/core_sonos.o build/core_shm.o build/audio_mode.o $(UPNP_OBJS) build/yeney.o build/sbstreamer.o build/sbencoder.o build/sonos-status.o build/sonos-position.o

all: yeney build/libqueueitems.a yeney-queue-dryrun build/libqueuecontroller.a

# These fixtures include ../ paths relative to a directory directly below src.
build/speaker-state-test build/websocket-timer-fixture: private EXTRA_INCLUDES = -iquote src/upnp
BRIDGE_INCLUDES = -Isrc -Ibuild -I. $(EXTRA_INCLUDES)
DEPFLAGS = -MMD -MP -MF $@.d

.DELETE_ON_ERROR:
# Compile-and-link commands can overwrite dependency output for each source.
# Ask the compiler to emit dependencies for all translation units in one pass.
depfile = $(if $(filter yeney-queue-dryrun,$@),build/)$@.d
define compile-program
$1 $(BRIDGE_INCLUDES) $(filter-out -o $@ -l% -Wl% %.o %.a,$2) -MM -MP -MT '$@' > $(depfile).tmp
$1 $(BRIDGE_INCLUDES) $2
mv $(depfile).tmp $(depfile)
endef

build build/upnp:
	mkdir -p $@

build/bridge_version.h build/.build-flags: | build

.PHONY: version-refresh
version-refresh: build/bridge_version.h
ifneq ($(shell python3 scripts/build-version.py --check),current)
build/bridge_version.h: FORCE
endif
build/bridge_version.h: | VERSION scripts/build-version.py
	python3 scripts/build-version.py

build/queue-native-decoder-test: tests/queue_native_decoder_test.cpp src/queue_native_decoder.cpp
	$(call compile-program,g++,-std=c++17 -g -O2 -Wall -Wextra tests/queue_native_decoder_test.cpp src/queue_native_decoder.cpp -pthread -o $@)

CORE_LIB = third_party/yeney-core/libyeneycore.a
.PHONY: core-library
core-library:
$(CORE_LIB): core-library
	$(MAKE) -C third_party/yeney-core libyeneycore.a

build/core_sonos.o: build/%.o: src/%.cpp
	g++ -std=c++17 -g -O3 -Wall -Wextra -Ithird_party/yeney-core $(BRIDGE_INCLUDES) $(DEPFLAGS) -c -o $@ $<

# Give the timer a deterministic turn without delaying production playback.
build/start-clock-bridge: $(filter-out build/queue_speaker.o,$(OBJS)) tests/start_clock_speaker.cpp src/queue_speaker.cpp build/libqueuecontroller.a build/libqueueitems.a $(CORE_LIB)
	g++ $(BRIDGE_INCLUDES) -std=c++17 -O2 -g -o $@ tests/start_clock_speaker.cpp $(filter %.o %.a,$^) -lFLAC++ -lFLAC -lssl -lcrypto -lpthread

yeney: $(OBJS) build/libqueuecontroller.a build/libqueueitems.a $(CORE_LIB)
	g++ -g -o $@ $^ \
		-lFLAC++ -lFLAC -lssl -lcrypto \
		-lpthread

LEGACY_OBJECTS = $(patsubst build/%,%,$(BRIDGE_OBJS))
LEGACY_DEPS = $(addsuffix .d,$(LEGACY_OBJECTS) $(TEST_PROGRAMS) yeney-queue-dryrun)
.PHONY: $(LEGACY_OBJECTS) bridge_version.h
$(LEGACY_OBJECTS) bridge_version.h: %: build/%

clean:
	rm -rf build
	rm -f yeney yeney-queue-dryrun $(TEST_PROGRAMS) $(LEGACY_OBJECTS) $(LEGACY_DEPS) $(addsuffix .tmp,$(LEGACY_DEPS)) libqueueitems.a libqueuecontroller.a \
		bridge_version.h bridge_version.h.tmp .build-flags .build-flags.tmp
	@rmdir upnp 2>/dev/null || true
	$(MAKE) -C third_party/yeney-core clean

.PHONY: test test-run install
test:
	python3 tests/run-tests.py python3 tests/test-runner.py --mode full

install: yeney-queue-dryrun smoke
	install -d -m 0755 /var/lib/yeney
	install -m 0755 yeney-queue-dryrun /usr/local/bin/yeney-queue-dryrun
	install -m 0755 scripts/yeney-queue-suite /usr/local/bin/yeney-queue-suite
	install -d -m 0755 /usr/local/lib/yeney
	install -m 0644 scripts/install_devices.py /usr/local/lib/yeney/install_devices.py
	install -m 0755 scripts/yeney-format /usr/local/bin/yeney-format
	install -m 0644 scripts/yeney_room_state.py /usr/local/bin/yeney_room_state.py
	install -m 0755 scripts/yeney-stream-pacing-suite /usr/local/bin/yeney-stream-pacing-suite
	install -m 0755 scripts/yeney-queue-device-suite /usr/local/bin/yeney-queue-device-suite
	install -d -m 0755 /usr/local/share/yeney
	install -m 0644 assets/sonos.svg /usr/local/share/yeney/sonos.svg
	install -m 0755 scripts/yeney-install-lms-icon /usr/local/bin/yeney-install-lms-icon
	scripts/install-devices.sh $(if $(LMS_PREFS_DIR),--lms-prefs-dir="$(LMS_PREFS_DIR)")
build/encoder-test: tests/audio_pack_fixture.cpp src/upnp/encoded_buffer.cpp tests/encoder_test.cpp src/sbencoder.cpp
	$(call compile-program,g++,-g -O2 -Wall -DSBENCODER_TEST -o $@ tests/encoder_test.cpp tests/audio_pack_fixture.cpp src/sbencoder.cpp src/upnp/encoded_buffer.cpp -lFLAC++ -lFLAC -lcrypto -lpthread)

build/resume-state-test: tests/resume_state_test.cpp
	$(call compile-program,g++,-g -O2 -Wall -o $@ tests/resume_state_test.cpp)

build/streamer-test: src/upnp/http_server.cpp src/upnp/gena.cpp src/upnp/xml.cpp src/upnp/discovery.cpp src/upnp/http.cpp src/upnp/encoded_buffer.cpp tests/streamer_test.cpp src/sbstreamer.cpp src/sbencoder.cpp
	$(call compile-program,g++,-g -O2 -Wall -o $@ tests/streamer_test.cpp src/sbstreamer.cpp src/sbencoder.cpp src/sonos-position.cpp src/upnp/http_server.cpp src/upnp/gena.cpp src/upnp/xml.cpp src/upnp/discovery.cpp src/upnp/http.cpp src/upnp/encoded_buffer.cpp -lFLAC++ -lFLAC -lcrypto -lpthread)

build/position-test: tests/position_test.cpp
	$(call compile-program,g++,-g -O2 -Wall -o $@ tests/position_test.cpp)
build/streamer-test: src/sonos-position.cpp

build/upnp-test: tests/upnp_test.cpp src/upnp/xml.cpp src/upnp/soap.cpp src/upnp/http.cpp src/upnp/discovery.cpp
	$(call compile-program,g++,-g -O2 -Wall -Wextra -o $@ $(filter %.cpp,$^))

build/own-control-test: tests/own_control_fixture.cpp $(OWN_UPNP_SOURCES)
	$(call compile-program,g++,-g -O2 -Wall -Wextra -o $@ $(filter %.cpp,$^) -lpthread)

build/speaker-state-test: tests/speaker_state_test.cpp src/upnp/xml.cpp src/upnp/discovery.cpp src/upnp/http.cpp
	$(call compile-program,g++,-g -O2 -Wall -Wextra -o $@ tests/speaker_state_test.cpp src/upnp/xml.cpp src/upnp/discovery.cpp src/upnp/http.cpp)

build/http-server-test: tests/http_server_fixture.cpp src/upnp/http_server.cpp
	$(call compile-program,g++,-g -O2 -Wall -Wextra -o $@ tests/http_server_fixture.cpp src/upnp/http_server.cpp src/upnp/gena.cpp src/upnp/xml.cpp src/upnp/discovery.cpp src/upnp/http.cpp -lpthread)

build/http-server-test: src/upnp/gena.cpp src/upnp/xml.cpp src/upnp/discovery.cpp src/upnp/http.cpp

build/stream-content-test: tests/stream_content_test.cpp src/upnp/soap.cpp src/upnp/xml.cpp
	$(call compile-program,g++,-g -O2 -Wall -Wextra -o $@ tests/stream_content_test.cpp src/upnp/soap.cpp src/upnp/xml.cpp)

build/encoded-buffer-test: tests/encoded_buffer_test.cpp src/upnp/encoded_buffer.cpp
	$(call compile-program,g++,-g -O2 -Wall -Wextra -o $@ tests/encoded_buffer_test.cpp src/upnp/encoded_buffer.cpp -lpthread)

build/range-history-test: tests/range_history_test.cpp
	$(call compile-program,g++,-std=c++17 -O2 -Wall -o $@ $<)
build/range-test: tests/range_fixture.cpp src/sbstreamer.cpp src/sbencoder.cpp src/sonos-position.cpp src/upnp/encoded_buffer.cpp
	$(call compile-program,g++,-std=c++17 -O2 -Wall -o $@ $(filter %.cpp,$^) -lFLAC++ -lFLAC -lcrypto -lpthread)

build/lead-test: tests/lead_fixture.cpp src/sbencoder.cpp src/upnp/encoded_buffer.cpp
	$(call compile-program,g++,-g -O2 -Wall -o $@ tests/lead_fixture.cpp src/sbencoder.cpp src/upnp/encoded_buffer.cpp -lFLAC++ -lFLAC -lcrypto -lpthread)

# Measurement-only timing probe fixtures.
build/timing-probe-test: tests/timing_probe_test.cpp
	$(call compile-program,g++,-std=c++17 -O2 -Wall -Wextra -o $@ $<)
build/timing-probe-resets-test: tests/timing_probe_resets_test.cpp src/sonos-position.cpp
	$(call compile-program,g++,-std=c++17 -O2 -Wall -Wextra -o $@ $(filter %.cpp,$^) -lpthread)
build/timing-probe-http-test: tests/timing_probe_http_fixture.cpp $(OWN_UPNP_SOURCES)
	$(call compile-program,g++,-std=c++17 -O2 -Wall -Wextra -o $@ $(filter %.cpp,$^) -lpthread)

build/timing-probe-field-test: tests/timing_probe_field_test.cpp
	$(call compile-program,g++,-std=c++17 -O2 -Wall -Wextra -o $@ $<)
build/timing-probe-settings-test: tests/timing_probe_settings_fixture.cpp
	$(call compile-program,g++,-std=c++17 -O2 -Wall -Wextra -o $@ $< -lpthread)

build/timing-contract-test: tests/timing_contract_test.cpp
	$(call compile-program,g++,-std=c++17 -O2 -Wall -Wextra -pthread -o $@ $<)

build/timing-tap-test: tests/timing_tap_test.cpp build/core_shm.o $(CORE_LIB)
	$(call compile-program,g++,-std=c++17 -O2 -Wall -Wextra -Ithird_party/yeney-core -pthread -o $@ $< build/core_shm.o $(CORE_LIB) -lFLAC)

build/core_shm.o: third_party/yeney-core/sinks/shm_v1/sink.cpp
	g++ -std=c++17 -O2 -Wall -Wextra -Ithird_party/yeney-core $(BRIDGE_INCLUDES) $(DEPFLAGS) -c -o $@ $<

build/lms-position-test: tests/lms_position_test.cpp
	$(call compile-program,g++,-std=c++17 -O2 -Wall -Wextra -pthread -o $@ $<)

build/cold-position-test: tests/cold_position_test.cpp
	$(call compile-program,g++,-std=c++17 -g -O2 -Wall -o $@ $<)

build/field-cold-test: tests/field_cold_test.cpp
	$(call compile-program,g++,-std=c++17 -O2 -Wall -Wextra -o $@ $<)

build/oct11-acquisition-test: tests/oct11_acquisition_test.cpp
	$(call compile-program,g++,-std=c++17 -O2 -Wall -Wextra -pthread -o $@ $<)

build/oct12-boundary-test: tests/oct12_boundary_test.cpp src/core_sonos.cpp build/core_shm.o $(CORE_LIB)
	$(call compile-program,g++,-std=c++17 -O2 -Wall -Wextra -Ithird_party/yeney-core -pthread -o $@ tests/oct12_boundary_test.cpp src/core_sonos.cpp build/core_shm.o $(CORE_LIB) -lFLAC)

build/queue_route.o build/queue_item_store.o build/second_reader.o build/reader_proof.o build/wav_writer.o build/flac_writer.o build/packed_flac.o: build/%.o: src/%.cpp
	g++ -std=c++17 -g -O2 -Wall -Wextra $(BRIDGE_INCLUDES) $(DEPFLAGS) -c -o $@ $<
QUEUE_ITEM_OBJS = build/queue_item_store.o build/second_reader.o build/reader_proof.o build/wav_writer.o build/flac_writer.o build/packed_flac.o build/queue_route.o
# Recreate the archive so incremental builds use the same member order as clean builds.
build/libqueueitems.a: $(QUEUE_ITEM_OBJS)
	rm -f $@.tmp
	ar rcs $@.tmp $^
	mv $@.tmp $@
# The item archive serves fixed FLAC ranges through the core decoder.
build/queue-row-order-test: tests/queue_row_order_test.cpp build/libqueueitems.a $(CORE_LIB)
	$(call compile-program,g++,-std=c++17 -O2 -Wall -Wextra $< build/libqueueitems.a $(CORE_LIB) -lFLAC -lcrypto -pthread -o $@)

build/queue-item-store-test: tests/queue_item_store_test.cpp build/libqueueitems.a $(CORE_LIB)
	$(call compile-program,g++,-std=c++17 -g -O2 -Wall -Wextra -o $@ $< build/libqueueitems.a $(CORE_LIB) -lFLAC -lcrypto -pthread)

build/core_queue_sink.o: src/core_queue_sink.cpp
	g++ -std=c++17 -g -O2 -Wall -Wextra $(BRIDGE_INCLUDES) $(DEPFLAGS) -c -o $@ $<
build/queue-declaration-test: tests/queue_declaration_test.cpp build/core_queue_sink.o build/libqueueitems.a $(CORE_LIB) src/upnp/queue_metadata.cpp build/upnp/xml.o
	$(call compile-program,g++,-std=c++17 -g -O2 -Wall -Wextra -Itests -o $@ $(filter %.cpp %.o %.a,$^) -lFLAC -lcrypto -pthread)
build/start-clock-test: tests/start_clock_test.cpp build/core_queue_sink.o build/libqueueitems.a $(CORE_LIB)
	$(call compile-program,g++,-std=c++17 -g -O2 -Wall -Wextra -o $@ $(filter %.cpp %.o %.a,$^) -lFLAC -lcrypto -pthread)
build/core-queue-sink-test: tests/core_queue_sink_test.cpp build/core_queue_sink.o build/libqueueitems.a $(CORE_LIB)
	$(call compile-program,g++,-std=c++17 -g -O2 -Wall -Wextra -o $@ $(filter %.cpp %.o %.a,$^) -lFLAC -lcrypto -pthread)

yeney-queue-dryrun: src/queue_dryrun.cpp build/core_queue_sink.o build/libqueueitems.a $(CORE_LIB)
	$(call compile-program,g++,-std=c++17 -g -O2 -Wall -Wextra -o $@ $(filter %.cpp %.o %.a,$^) -lFLAC -lcrypto -pthread)

build/queue-flac-writer-test: tests/queue_flac_writer_test.cpp build/flac_writer.o build/packed_flac.o
	$(call compile-program,g++,-std=c++17 -O2 -Wall -Wextra -o $@ $(filter %.cpp %.o,$^) -lFLAC -lcrypto)

# Compare HTTP ranges with a complete core decode.
# Keep the diagnostic fixture independent of private audio and networking.
build/reader-proof-test: tests/reader_proof_test.cpp build/libqueueitems.a $(CORE_LIB)
	$(call compile-program,g++,-std=c++17 -O2 -Wall -Wextra -o $@ $< build/libqueueitems.a $(CORE_LIB) -lFLAC -lcrypto -pthread)

build/second-reader-test: tests/second_reader_test.cpp build/libqueueitems.a build/upnp/http_server.o build/upnp/gena.o build/upnp/xml.o build/upnp/discovery.o build/upnp/http.o $(CORE_LIB)
	$(call compile-program,g++,-std=c++17 -O2 -Wall -Wextra -o $@ $(filter %.cpp %.o %.a,$^) -lFLAC -lcrypto -pthread)

build/queue-flac-http-test: tests/queue_flac_http_test.cpp build/libqueueitems.a build/upnp/http_server.o build/upnp/gena.o build/upnp/xml.o build/upnp/discovery.o build/upnp/http.o $(CORE_LIB)
	$(call compile-program,g++,-std=c++17 -O2 -Wall -Wextra -o $@ $(filter %.cpp %.o %.a,$^) -lFLAC -lcrypto -pthread)

build/queue-route-test: tests/queue_route_test.cpp build/libqueueitems.a build/upnp/http_server.o build/upnp/gena.o build/upnp/xml.o build/upnp/discovery.o build/upnp/http.o $(CORE_LIB)
	$(call compile-program,g++,-std=c++17 -g -O2 -Wall -Wextra -o $@ $(filter %.cpp %.o %.a,$^) -lFLAC -lcrypto -pthread)

build/queue-metadata-test: tests/queue_metadata_test.cpp src/upnp/queue_metadata.cpp src/upnp/xml.cpp
	$(call compile-program,g++,-std=c++17 -g -O2 -Wall -Wextra -o $@ $(filter %.cpp,$^))

build/queue-actions-test: tests/queue_actions_test.cpp src/upnp/queue_actions.cpp
	$(call compile-program,g++,-std=c++17 -g -O2 -Wall -Wextra -o $@ $(filter %.cpp,$^))

build/queue-ownership-test: tests/queue_ownership_test.cpp src/upnp/queue_ownership.cpp
	$(call compile-program,g++,-std=c++17 -g -O2 -Wall -Wextra -o $@ $(filter %.cpp,$^))

build/playback-mode-test: tests/playback_mode_test.cpp
	$(call compile-program,g++,-std=c++17 -g -O2 -Wall -Wextra -o $@ $<)

QUEUE_CONTROLLER_OBJS = build/upnp/queue_coordinator.o build/upnp/queue_actions.o build/upnp/queue_ownership.o build/upnp/queue_metadata.o
build/upnp/queue_coordinator.o: src/upnp/queue_coordinator.cpp
build/upnp/queue_actions.o: src/upnp/queue_actions.cpp
build/upnp/queue_ownership.o: src/upnp/queue_ownership.cpp
build/upnp/queue_metadata.o: src/upnp/queue_metadata.cpp
$(QUEUE_CONTROLLER_OBJS):
	g++ -std=c++17 -g -O2 -Wall -Wextra $(BRIDGE_INCLUDES) $(DEPFLAGS) -c -o $@ $<
build/libqueuecontroller.a: $(QUEUE_CONTROLLER_OBJS)
	ar rcs $@ $^
build/queue-position-test: tests/queue_position_test.cpp
	$(call compile-program,g++,-std=c++17 -O2 -Wall -Wextra -o $@ $<)

build/stream-metrics-test: tests/stream_metrics_test.cpp
	$(call compile-program,g++,-std=c++17 -O2 -Wall -Wextra -pthread -o $@ $<)

build/stream-pacing-test: tests/stream_pacing_test.cpp src/upnp/encoded_buffer.cpp
	$(call compile-program,g++,-std=c++17 -O2 -Wall -Wextra -pthread -o $@ $< src/upnp/encoded_buffer.cpp)

build/encoded-backpressure-test: tests/encoded_backpressure_test.cpp src/upnp/encoded_buffer.cpp
	$(call compile-program,g++,-std=c++17 -O2 -Wall -Wextra -pthread -o $@ tests/encoded_backpressure_test.cpp src/upnp/encoded_buffer.cpp)

build/stream-pacing-encoder-test: tests/stream_pacing_encoder_test.cpp src/sbencoder.cpp src/upnp/encoded_buffer.cpp
	$(call compile-program,g++,-std=c++17 -O2 -Wall -Wextra -DSBENCODER_TEST -pthread -o $@ tests/stream_pacing_encoder_test.cpp src/sbencoder.cpp src/upnp/encoded_buffer.cpp -lFLAC++ -lFLAC)

build/stream-metrics-lifetime-test: tests/stream_metrics_lifetime_test.cpp
	$(call compile-program,g++,-std=c++17 -g -O1 -Wall -Wextra -fsanitize=address -fno-omit-frame-pointer -pthread -o $@ $<)

$(QUEUE_ROOM_OBJS): build/%.o: src/%.cpp
	g++ -std=c++17 -g -O2 -Wall -Wextra $(BRIDGE_INCLUDES) $(DEPFLAGS) -c -o $@ $<

build/xml-sanitize-test: tests/xml_sanitize_test.cpp src/upnp/xml.cpp
	$(call compile-program,g++,-std=c++17 -O2 -Wall -Wextra -o $@ tests/xml_sanitize_test.cpp src/upnp/xml.cpp)

build/room-status-test: tests/room_status_test.cpp
	$(call compile-program,$(CXX),-std=c++17 -O2 -Wall -Wextra -pthread -o $@ $<)

build/queue-source-test: tests/queue_source_test.cpp
	$(call compile-program,$(CXX),-std=c++17 -Wall -Wextra -o $@ tests/queue_source_test.cpp)

build/lms-icon-test: tests/lms_icon_fixture.cpp
	$(call compile-program,g++,-std=c++17 -O2 -Wall -Wextra -pthread -o $@ $<)

build/lms-icon-connection-test: tests/lms_icon_connection.cpp $(CORE_LIB)
	$(call compile-program,g++,-std=c++17 -O2 -Wall -Wextra -Ithird_party/yeney-core -pthread -o $@ $< $(CORE_LIB) -lFLAC)

build/volume-test: tests/volume_test.cpp src/volume_control.cpp
	$(call compile-program,g++,-std=c++17 -O2 -Wall -Wextra -o $@ tests/volume_test.cpp src/volume_control.cpp)

build/podcast-sink-test: tests/podcast_sink_test.cpp build/core_queue_sink.o build/libqueueitems.a $(CORE_LIB)
	$(call compile-program,g++,-std=c++17 -g -O2 -Wall -Wextra -o $@ $(filter %.cpp %.o %.a,$^) -lFLAC -lcrypto -pthread)

build/podcast-metadata-fixture: tests/podcast_metadata_fixture.cpp build/libqueuecontroller.a build/upnp/xml.o
	$(call compile-program,$(CXX),-std=c++17 -O2 -Wall -Wextra -pthread -o $@ $< build/libqueuecontroller.a build/upnp/xml.o)

build/queue-window-test: tests/queue_window_test.cpp
	$(call compile-program,g++,-std=c++17 -O2 -Wall -Wextra -o $@ $<)

build/consumption-diagnostic-test: tests/consumption_diagnostic_test.cpp
	$(call compile-program,$(CXX),-std=c++17 -O2 -Wall -Wextra -pthread -o $@ $<)

.PHONY: navigation-soak navigation-targeted

build/seek-worker-test: tests/seek_worker_test.cpp build/core_queue_sink.o build/libqueueitems.a $(CORE_LIB)
	$(call compile-program,g++,-std=c++17 -g -O2 -Wall -Wextra -fno-access-control -Itests -o $@ tests/seek_worker_test.cpp build/core_queue_sink.o build/libqueueitems.a $(CORE_LIB) -lFLAC -lcrypto -pthread)

.PHONY: full-queue-pressure full-queue-pressure-soak

.PHONY: full-queue-acceptance
full-queue-acceptance: yeney
	YENEY_FULLQ=1 YENEY_FULLQ_PAUSED=1 python3 tests/real_lms_test.py
	@set -e; for codec in flac alac wav; do for rows in 12 100 500; do \
	    YENEY_FULLQ=1 YENEY_FULLQ_CODEC=$$codec YENEY_FULLQ_ROWS=$$rows python3 tests/real_lms_test.py; \
	done; done
	YENEY_FULLQ=1 YENEY_FULLQ_GENERATION=1 python3 tests/real_lms_test.py
	YENEY_FULLQ=1 YENEY_FULLQ_QUOTA_MIB=24 python3 tests/real_lms_test.py
	YENEY_FULLQ=1 YENEY_FULLQ_REJECT_BATCHES=1 python3 tests/real_lms_test.py
	YENEY_REAL_LMS_NAV_INVARIANTS=1 YENEY_NAV_CASE=B1 YENEY_FULLQ_Q8=1 python3 tests/real_lms_test.py

.PHONY: test-fast test-fast-run
test-fast:
	$(MAKE) -C third_party/yeney-core format-check
	python3 tests/run-tests.py python3 tests/test-runner.py --mode fast --serial

build/speaker_websocket.o: src/speaker_websocket.cpp
	g++ -std=c++17 -g -O2 -Wall -Wextra $(BRIDGE_INCLUDES) $(DEPFLAGS) -c -o $@ $<

build/speaker-position-fit-test: tests/speaker_position_fit_test.cpp
	$(call compile-program,g++,-std=c++17 -O2 -Wall -Wextra $< -o $@)

build/speaker-position-replay-test: tests/speaker_position_replay_test.cpp
	$(call compile-program,g++,-std=c++17 -O2 -Wall -Wextra $< -o $@)

build/speaker-websocket-fixture: tests/speaker_websocket_fixture.cpp src/speaker_websocket.cpp
	$(call compile-program,g++,-std=c++17 -O2 -Wall -Wextra tests/speaker_websocket_fixture.cpp src/speaker_websocket.cpp -lssl -lcrypto -pthread -o $@)

build/websocket-timer-fixture: tests/websocket_timer_fixture.cpp src/speaker_websocket.cpp
	$(call compile-program,g++,-std=c++17 -O2 -Wall -Wextra tests/websocket_timer_fixture.cpp -lssl -lcrypto -pthread -o $@)

.PHONY: speaker-position-test

build/native-mp4-fixture: tests/native_mp4_fixture.cpp src/queue_native_decoder.cpp $(CORE_LIB)
	$(call compile-program,g++,-std=c++17 -O2 -Wall -Wextra tests/native_mp4_fixture.cpp src/queue_native_decoder.cpp $(CORE_LIB) -lFLAC -pthread -o $@)

.PHONY: native-mp4-test

build/native-pcm-fixture: tests/native_pcm_fixture.cpp src/queue_native_decoder.cpp $(CORE_LIB)
	$(call compile-program,g++,-std=c++17 -O2 -Wall -Wextra tests/native_pcm_fixture.cpp src/queue_native_decoder.cpp $(CORE_LIB) -lFLAC -pthread -o $@)

.PHONY: native-pcm-test

.PHONY: test-serial test-run test-fast-run test-build test-fast-build
test-serial:
	python3 tests/run-tests.py python3 tests/test-runner.py --mode full --serial
test-run:
	python3 tests/test-runner.py --mode full
test-fast-run:
	python3 tests/test-runner.py --mode fast --serial
test-build:
	python3 tests/test-runner.py --mode full --build-only
test-fast-build:
	python3 tests/test-runner.py --mode fast --build-only

.PHONY: full-queue-pressure
full-queue-pressure:
	python3 tests/test-runner.py --selection full-queue-pressure

.PHONY: full-queue-pressure-soak
full-queue-pressure-soak:
	python3 tests/test-runner.py --selection full-queue-pressure-soak

.PHONY: native-mp4-test
native-mp4-test:
	python3 tests/test-runner.py --selection native-mp4-test

.PHONY: native-pcm-test
native-pcm-test:
	python3 tests/test-runner.py --selection native-pcm-test

.PHONY: navigation-soak
navigation-soak:
	python3 tests/test-runner.py --selection navigation-soak

.PHONY: navigation-targeted
navigation-targeted:
	python3 tests/test-runner.py --selection navigation-targeted

.PHONY: speaker-position-test
speaker-position-test:
	python3 tests/test-runner.py --selection speaker-position-test


BRIDGE_OBJS = $(OBJS) $(QUEUE_CONTROLLER_OBJS) $(QUEUE_ITEM_OBJS)
EXPLICIT_OBJS = build/speaker_websocket.o build/core_sonos.o build/core_shm.o build/core_queue_sink.o $(QUEUE_ROOM_OBJS) $(QUEUE_CONTROLLER_OBJS) $(QUEUE_ITEM_OBJS)
TEST_PROGRAMS = queue-native-decoder-test encoder-test resume-state-test streamer-test \
    position-test upnp-test own-control-test speaker-state-test \
    http-server-test stream-content-test encoded-buffer-test range-history-test \
    range-test lead-test timing-probe-test timing-probe-resets-test \
    timing-probe-http-test timing-probe-field-test timing-probe-settings-test timing-contract-test \
    timing-tap-test lms-position-test cold-position-test field-cold-test \
    oct11-acquisition-test oct12-boundary-test queue-row-order-test queue-item-store-test \
    queue-declaration-test start-clock-test start-clock-bridge core-queue-sink-test queue-flac-writer-test queue-flac-http-test second-reader-test reader-proof-test \
    queue-route-test queue-metadata-test queue-actions-test queue-ownership-test \
    playback-mode-test queue-position-test stream-metrics-test stream-pacing-test \
    encoded-backpressure-test stream-pacing-encoder-test stream-metrics-lifetime-test xml-sanitize-test \
    room-status-test queue-source-test lms-icon-test lms-icon-connection-test \
    volume-test podcast-sink-test podcast-metadata-fixture queue-window-test \
    consumption-diagnostic-test seek-worker-test speaker-position-fit-test speaker-position-replay-test \
    speaker-websocket-fixture websocket-timer-fixture native-mp4-fixture native-pcm-fixture \
    yeney-smoke-server
PROGRAMS = yeney-queue-dryrun $(addprefix build/,$(TEST_PROGRAMS))
.PHONY: $(TEST_PROGRAMS) libqueuecontroller.a libqueueitems.a
$(TEST_PROGRAMS) libqueuecontroller.a libqueueitems.a: %: build/%

DEP_TARGETS = $(BRIDGE_OBJS) $(PROGRAMS)
DEPS = $(addsuffix .d,$(filter-out yeney-queue-dryrun,$(DEP_TARGETS))) build/yeney-queue-dryrun.d

$(filter-out $(EXPLICIT_OBJS),$(BRIDGE_OBJS)): build/%.o: src/%.cpp
	$(COMPILE.cpp) $(BRIDGE_INCLUDES) $(DEPFLAGS) $(OUTPUT_OPTION) $<

.PHONY: FORCE smoke
FORCE:

# Preserve the stamp's timestamp when the effective flags and core pin agree.
quote = '$(subst ','"'"',$1)'
core_pin := $(shell git rev-parse HEAD:third_party/yeney-core)
build_flags := $(call quote,$(CXX)) $(call quote,$(CXXFLAGS)) $(call quote,$(CPPFLAGS)) \
    $(call quote,$(TARGET_ARCH)) $(call quote,$(COMPILE.cpp)) $(call quote,$(OUTPUT_OPTION)) $(core_pin)
ifneq ($(shell printf '%s\n' $(build_flags) | cmp -s - build/.build-flags && printf current),current)
build/.build-flags: FORCE
endif
build/.build-flags:
	@printf '%s\n' $(build_flags) > $@.tmp
	@mv -f $@.tmp $@

$(filter build/upnp/%,$(BRIDGE_OBJS)): | build/upnp
$(DEP_TARGETS): Makefile build/.build-flags | build/bridge_version.h
$(filter-out $(patsubst %.d,%,$(wildcard $(DEPS))) $(if $(wildcard build/yeney-queue-dryrun.d),yeney-queue-dryrun),$(DEP_TARGETS)): FORCE

build/yeney-smoke-server: tests/queue_smoke_server.cpp build/libqueueitems.a build/upnp/http_server.o build/upnp/gena.o build/upnp/xml.o build/upnp/discovery.o build/upnp/http.o $(CORE_LIB)
	$(call compile-program,g++,-std=c++17 -O2 -Wall -Wextra -o $@ $(filter %.cpp %.o %.a,$^) -Wl$(comma)--wrap=bind -lFLAC -lcrypto -pthread)

comma := ,
smoke: yeney build/yeney-smoke-server
	@./build/yeney-smoke-server

-include $(DEPS)
