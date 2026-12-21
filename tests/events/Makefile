# Standalone unit tests for the PURE event draft rules. Native g++, no server deps.
# Run:  make -C tests/events run   (reuses the matchmaking test framework)
REPO_ROOT := ../..
CXX       := g++
CXXFLAGS  := -std=c++17 -I$(REPO_ROOT) -I. -O0 -g -Wall -Wextra

CORE_SRC := $(REPO_ROOT)/src/ControlServer/EventService/EventDraft.cpp
TEST_SRC := ../matchmaking/main.cpp test_draft.cpp
BIN := event_tests

$(BIN): $(CORE_SRC) $(TEST_SRC)
	$(CXX) $(CXXFLAGS) -o $@ $(CORE_SRC) $(TEST_SRC)

.PHONY: run clean
run: $(BIN)
	./$(BIN)

clean:
	rm -f $(BIN)
