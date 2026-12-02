CXX      := g++
CXXFLAGS := -std=c++17 -Wall -Wextra -Wpedantic -Werror -Isrc
RFLAGS   := -O3
LDFLAGS  := -lpthread

.PHONY: all test clean

all: exchange feed_handler demo test_order_book

exchange: src/exchange.cpp src/common.hpp
	@echo "  [CXX] exchange"
	$(CXX) $(CXXFLAGS) $(RFLAGS) $< -o exchange $(LDFLAGS)

feed_handler: src/feed_handler.cpp src/common.hpp src/order_book.hpp
	@echo "  [CXX] feed_handler"
	$(CXX) $(CXXFLAGS) $(RFLAGS) $< -o feed_handler $(LDFLAGS)

demo: src/demo.cpp src/common.hpp src/order_book.hpp
	@echo "  [CXX] demo"
	$(CXX) $(CXXFLAGS) $(RFLAGS) $< -o demo $(LDFLAGS)

test_order_book: tests/test_order_book.cpp src/common.hpp src/order_book.hpp
	@echo "  [CXX] test_order_book"
	$(CXX) $(CXXFLAGS) -O1 -g -fsanitize=address,undefined $< -o test_order_book $(LDFLAGS)

test: test_order_book
	./test_order_book

clean:
	rm -f exchange feed_handler demo test_order_book
