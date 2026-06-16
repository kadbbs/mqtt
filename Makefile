CXX ?= g++
CXXFLAGS ?= -std=c++17 -Wall -Wextra -Wpedantic -O2

BINARIES := mqtt_server mqtt_client

.PHONY: all clean

all: $(BINARIES)

mqtt_server: server.cpp mqtt.hpp
	$(CXX) $(CXXFLAGS) -o $@ server.cpp

mqtt_client: client.cpp mqtt.hpp
	$(CXX) $(CXXFLAGS) -o $@ client.cpp

clean:
	rm -f $(BINARIES)
