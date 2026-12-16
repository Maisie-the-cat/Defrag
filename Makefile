CXX ?= g++
CXXFLAGS ?= -std=c++17 -O2 -Wall -Wextra -Wpedantic -pthread
LDFLAGS ?= -pthread
LDLIBS ?= -lncurses
SANITIZER_FLAGS = -fsanitize=address,undefined -fno-omit-frame-pointer -g

TARGET = defrag
SRCS = defrag_gui.cpp defrag_core.cpp
OBJS = $(SRCS:.cpp=.o)
TEST_TARGET = core_tests
XATTR_TEST_TARGET = xattr_tests
ASAN_TEST_TARGET = core_tests_asan
ASAN_XATTR_TEST_TARGET = xattr_tests_asan

all: $(TARGET)

# The full binary needs ncurses. Fail with a clear message instead of a
# cryptic "ncurses.h: No such file or directory" from the compiler.
check-ncurses:
	@printf '#include <ncurses.h>\nint main(){return 0;}\n' > /tmp/.defrag-ncurses-test.cpp
	@if ! $(CXX) $(CXXFLAGS) -c /tmp/.defrag-ncurses-test.cpp -o /tmp/.defrag-ncurses-test.o 2>/dev/null; then \
	  echo "error: ncurses development headers not found — install libncurses-dev" >&2; \
	  rm -f /tmp/.defrag-ncurses-test.cpp /tmp/.defrag-ncurses-test.o; \
	  exit 1; \
	fi
	@rm -f /tmp/.defrag-ncurses-test.cpp /tmp/.defrag-ncurses-test.o

$(TARGET): check-ncurses $(OBJS)
	$(CXX) $(CXXFLAGS) -o $@ $(OBJS) $(LDFLAGS) $(LDLIBS)

%.o: %.cpp defrag_core.h
	$(CXX) $(CXXFLAGS) -c $< -o $@

$(TEST_TARGET): tests/core_tests.cpp defrag_core.cpp defrag_core.h
	$(CXX) $(CXXFLAGS) -o $@ tests/core_tests.cpp $(LDFLAGS)

$(XATTR_TEST_TARGET): tests/xattr_tests.cpp defrag_core.cpp defrag_core.h
	$(CXX) $(CXXFLAGS) -o $@ tests/xattr_tests.cpp $(LDFLAGS)

$(ASAN_TEST_TARGET): tests/core_tests.cpp defrag_core.cpp defrag_core.h
	$(CXX) $(CXXFLAGS) $(SANITIZER_FLAGS) -o $@ tests/core_tests.cpp $(LDFLAGS)

$(ASAN_XATTR_TEST_TARGET): tests/xattr_tests.cpp defrag_core.cpp defrag_core.h
	$(CXX) $(CXXFLAGS) $(SANITIZER_FLAGS) -o $@ tests/xattr_tests.cpp $(LDFLAGS)

test: $(TEST_TARGET) $(XATTR_TEST_TARGET)
	./$(TEST_TARGET)
	./$(XATTR_TEST_TARGET)

# Build both test suites with AddressSanitizer and UndefinedBehaviorSanitizer
# (with leak detection) and run them.
check: sanitizers

sanitizers: $(ASAN_TEST_TARGET) $(ASAN_XATTR_TEST_TARGET)
	ASAN_OPTIONS=detect_leaks=1 ./$(ASAN_TEST_TARGET)
	ASAN_OPTIONS=detect_leaks=1 ./$(ASAN_XATTR_TEST_TARGET)

clean:
	rm -f $(OBJS) $(TARGET) $(TEST_TARGET) $(XATTR_TEST_TARGET) $(ASAN_TEST_TARGET) $(ASAN_XATTR_TEST_TARGET)

.PHONY: all clean test check sanitizers check-ncurses
