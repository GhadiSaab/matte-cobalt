CXX := g++
CXXFLAGS := -O2 -std=c++17 -fPIC -DSTARBOARD \
  -Istarboard-ref \
  -DSTARBOARD_CONFIGURATION_INCLUDE=\"$(CURDIR)/src/matte_sb_config.h\" \
  -Wno-unused-parameter -Wno-deprecated-declarations

LDFLAGS := -rdynamic -Wl,--export-dynamic -lEGL -lGLESv2 -ldl -lpthread

matte-cobalt-smoke: src/main.cpp src/matte_starboard.cpp src/sb_punch_out.cpp starboard-ref/starboard/shared/gles/system_gles3.cc
	$(CXX) $(CXXFLAGS) $^ -o $@ $(LDFLAGS)

clean:
	rm -f matte-cobalt-smoke target/player-test target/test-engine.so target/surfaces-test target/gbm/libgbm.so.1

.PHONY: test
test:
	mkdir -p target
	$(CXX) $(CXXFLAGS) -shared tests/engine.cpp -o target/test-engine.so
	$(CXX) $(CXXFLAGS) -Isrc tests/player.cpp src/matte_starboard.cpp src/sb_punch_out.cpp starboard-ref/starboard/shared/gles/system_gles3.cc -o target/player-test $(LDFLAGS)
	timeout 10 target/player-test
	timeout 10 target/player-test rpi3
	timeout 10 target/player-test sw-vp9
	mkdir -p target/gbm
	$(CXX) $(CXXFLAGS) -shared tests/gbm.cpp -o target/gbm/libgbm.so.1
	$(CXX) $(CXXFLAGS) -Isrc tests/surfaces.cpp src/matte_starboard.cpp src/sb_punch_out.cpp starboard-ref/starboard/shared/gles/system_gles3.cc -o target/surfaces-test $(LDFLAGS)
	LD_LIBRARY_PATH=target/gbm timeout 10 target/surfaces-test
