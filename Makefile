CXX      := g++
CXXFLAGS := -std=c++17 -O3 -march=native -Wall -Wextra -Wpedantic
HDRS     := order.h memory_pool.h price_level.h limit_order_book.h

.PHONY: all run test clean

all: hft_engine test_engine

hft_engine: main.cpp $(HDRS)
	$(CXX) $(CXXFLAGS) -o hft_engine main.cpp

test_engine: test_engine.cpp $(HDRS)
	$(CXX) $(CXXFLAGS) -o test_engine test_engine.cpp

run: hft_engine
	./hft_engine

test: test_engine
	./test_engine

clean:
	rm -f hft_engine hft_engine.exe test_engine test_engine.exe
