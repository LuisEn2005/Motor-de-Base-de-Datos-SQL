CXX      := g++
CXXFLAGS := -std=c++17 -Wall -Wextra -Wpedantic -O2 -pthread

TARGET           = db_engine
SRC              = src/main.cpp
TEST_TARGET      := build/tests
TEST_SOURCES     := $(wildcard tests/test_*.cpp)
BENCHMARK_TARGET := build/benchmark

# ── Ejecutables del trabajo final ───────────────────────────────
SERVER_TARGET := db_server
CLIENT_TARGET := db_client
SEED_TARGET   := db_seed

# ── Cabeceras existentes ────────────────────────────────────────
INDEX_HEADERS     := $(wildcard src/index/*.hpp)
STORAGE_HEADERS   := $(wildcard src/storage/*.hpp)
BENCHMARK_HEADERS := $(wildcard src/benchmark/*.hpp)
DEMO_HEADERS      := $(wildcard src/demo/*.hpp)

# ── Compilador SQL (nuevos) ─────────────────────────────────────
SQL_LEXER_SRC   := src/lexer/token.cpp \
                   src/lexer/lexer.cpp  \
                   src/lexer/input.cpp
SQL_PARSER_SRC  := src/parser_ll1/grammar.cpp    \
                   src/parser_ll1/parser.cpp      \
                   src/parser_ll1/parse_table.cpp \
                   src/parser_ll1/trace.cpp
SQL_SEM_SRC     := src/semantic_analyzer/catalog.cpp          \
                   src/semantic_analyzer/ast_builder.cpp       \
                   src/semantic_analyzer/ast_printer.cpp       \
                   src/semantic_analyzer/semantic_analyzer.cpp
# .cpp nuevos de estas carpetas se compilan solos (wildcard)
EXEC_SOURCES    := $(wildcard src/execution_engine/*.cpp)
NET_SOURCES     := $(wildcard src/network/*.cpp)
SQL_SOURCES     := $(SQL_LEXER_SRC) $(SQL_PARSER_SRC) $(SQL_SEM_SRC) $(EXEC_SOURCES)
SQL_HEADERS     := $(wildcard src/lexer/*.h)      \
                   $(wildcard src/parser_ll1/*.h)     \
                   $(wildcard src/semantic_analyzer/*.h)   \
                   $(wildcard src/execution_engine/*.hpp) \
                   $(wildcard src/network/*.hpp)

# ── Flags de include ────────────────────────────────────────────
INCLUDES := -Isrc -Isrc/lexer -Isrc/parser_ll1 -Isrc/semantic_analyzer -Isrc/execution_engine -Isrc/network

# ───────────────────────────────────────────────────────────────
all: $(TARGET)

$(TARGET): $(SRC) $(SQL_SOURCES) \
           $(INDEX_HEADERS) $(STORAGE_HEADERS) \
           $(BENCHMARK_HEADERS) $(DEMO_HEADERS) $(SQL_HEADERS)
	$(CXX) $(CXXFLAGS) $(INCLUDES) -o $(TARGET) $(SRC) $(SQL_SOURCES)

clean:
	rm -rf $(TARGET) $(SERVER_TARGET) $(CLIENT_TARGET) $(SEED_TARGET) build

# ── Tests (almacenamiento + SQL + concurrencia) ────────────────
SAN_THREAD  := -fsanitize=thread -g -O1
SAN_ADDRESS := -fsanitize=address,undefined -g -O1

$(TEST_TARGET): $(TEST_SOURCES) $(SQL_SOURCES) $(NET_SOURCES) tests/test_framework.hpp \
                $(INDEX_HEADERS) $(STORAGE_HEADERS) $(BENCHMARK_HEADERS) $(SQL_HEADERS)
	mkdir -p build
	$(CXX) $(CXXFLAGS) $(INCLUDES) -Itests $(TEST_SOURCES) $(SQL_SOURCES) $(NET_SOURCES) -o $@

test: $(TEST_TARGET)
	./$(TEST_TARGET)

# Mismas pruebas con ThreadSanitizer (detecta data races)
tsan: $(TEST_SOURCES) $(SQL_SOURCES) $(NET_SOURCES) $(SQL_HEADERS) $(STORAGE_HEADERS) $(INDEX_HEADERS)
	mkdir -p build
	$(CXX) $(CXXFLAGS) $(SAN_THREAD) $(INCLUDES) -Itests $(TEST_SOURCES) $(SQL_SOURCES) $(NET_SOURCES) -o build/tests_tsan
	./build/tests_tsan

# Mismas pruebas con AddressSanitizer + UBSan (memoria y comportamiento indefinido)
asan: $(TEST_SOURCES) $(SQL_SOURCES) $(NET_SOURCES) $(SQL_HEADERS) $(STORAGE_HEADERS) $(INDEX_HEADERS)
	mkdir -p build
	$(CXX) $(CXXFLAGS) $(SAN_ADDRESS) $(INCLUDES) -Itests $(TEST_SOURCES) $(SQL_SOURCES) $(NET_SOURCES) -o build/tests_asan
	./build/tests_asan

# ── Servidor, cliente y datos de prueba (se completan en E2 y E4) ─
SERVER_DEPS := src/server_main.cpp $(SQL_SOURCES) $(NET_SOURCES) \
               $(INDEX_HEADERS) $(STORAGE_HEADERS) $(SQL_HEADERS)

$(SERVER_TARGET): $(SERVER_DEPS)
	$(CXX) $(CXXFLAGS) $(INCLUDES) -o $@ src/server_main.cpp $(SQL_SOURCES) $(NET_SOURCES)

$(CLIENT_TARGET): src/client_main.cpp $(NET_SOURCES) $(SQL_HEADERS)
	$(CXX) $(CXXFLAGS) $(INCLUDES) -o $@ src/client_main.cpp $(NET_SOURCES)

$(SEED_TARGET): src/seed_main.cpp $(SQL_SOURCES) $(STORAGE_HEADERS)
	$(CXX) $(CXXFLAGS) $(INCLUDES) -o $@ src/seed_main.cpp $(SQL_SOURCES)

server: $(SERVER_TARGET)
client: $(CLIENT_TARGET)
seed: $(SEED_TARGET)

# ── Benchmark ──────────────────────────────────────────────────
$(BENCHMARK_TARGET): src/benchmark_main.cpp \
                     $(BENCHMARK_HEADERS) $(INDEX_HEADERS) $(STORAGE_HEADERS)
	mkdir -p build
	$(CXX) $(CXXFLAGS) -Isrc src/benchmark_main.cpp -o $@

benchmark: $(BENCHMARK_TARGET)
	./$(BENCHMARK_TARGET) $(ARGS)

.PHONY: all clean test tsan asan benchmark server client seed
