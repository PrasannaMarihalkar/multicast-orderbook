CXX      := g++
CXXFLAGS := -std=c++17 -Wall -Wextra -Wpedantic -Isrc
RFLAGS   := -O3 
LDFLAGS  := -lpthread

.PHONY: all clean

all: exchange feed_handler demo

exchange: src/exchange.cpp src/common.hpp
	@echo "  [CXX] exchange"
	$(CXX) $(CXXFLAGS) $(RFLAGS) $< -o exchange $(LDFLAGS)

feed_handler: src/feed_handler.cpp src/common.hpp src/order_book.hpp
	@echo "  [CXX] feed_handler"
	$(CXX) $(CXXFLAGS) $(RFLAGS) $< -o feed_handler $(LDFLAGS)

demo: src/demo.cpp src/common.hpp src/order_book.hpp
	@echo "  [CXX] demo"
	$(CXX) $(CXXFLAGS) $(RFLAGS) $< -o demo $(LDFLAGS)

clean:
	rm -f exchange feed_handler demo
