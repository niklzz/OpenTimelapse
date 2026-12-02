# Host build (macOS/Linux). The ESP32 firmware will reuse drivers/ as-is.
CXX ?= c++
CXXFLAGS ?= -std=c++17 -O2 -Wall -Wextra -Idrivers

DRIVERS = drivers/ptpip/ptpip.cpp drivers/sony/sony.cpp
HDRS = drivers/camera.h drivers/ptpip/ptpip.h drivers/sony/sony.h

build/lapse: platform/host/main.cpp $(DRIVERS) $(HDRS)
	@mkdir -p build
	$(CXX) $(CXXFLAGS) -o $@ platform/host/main.cpp $(DRIVERS)

build/test_sony: drivers/sony/test_props.cpp $(DRIVERS) $(HDRS)
	@mkdir -p build
	$(CXX) $(CXXFLAGS) -UNDEBUG -o $@ drivers/sony/test_props.cpp $(DRIVERS)

test: build/test_sony
	./build/test_sony

clean:
	rm -rf build

.PHONY: test clean
