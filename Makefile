CC      = gcc
CFLAGS  = -Wall -Wextra -g -Iinclude
LDFLAGS = -Llib -lbf -Wl,-rpath,lib

BIN_DIR = bin

.PHONY: all clean test_isam test_sort

all: $(BIN_DIR)/dbsh

$(BIN_DIR):
	mkdir -p $(BIN_DIR)

$(BIN_DIR)/dbsh: $(BIN_DIR) src/bf_utils.c src/hp_file.c src/catalog.c src/isam.c src/sort.c src/operators.c src/dbsh.c
	$(CC) $(CFLAGS) -o $@ src/bf_utils.c src/hp_file.c src/catalog.c src/isam.c src/sort.c src/operators.c src/dbsh.c $(LDFLAGS)

test_isam: $(BIN_DIR) src/bf_utils.c src/isam.c tests/test_isam.c
	$(CC) $(CFLAGS) -o $(BIN_DIR)/test_isam src/bf_utils.c src/isam.c tests/test_isam.c $(LDFLAGS)
	mkdir -p data
	./$(BIN_DIR)/test_isam

$(BIN_DIR)/test_sort: $(BIN_DIR) src/bf_utils.c src/isam.c src/sort.c tests/test_sort.c include/common.h include/hp_file.h include/catalog.h include/isam.h include/sort.h
	mkdir -p data
	$(CC) $(CFLAGS) -o $@ src/bf_utils.c src/isam.c src/sort.c tests/test_sort.c $(LDFLAGS)

test_sort: $(BIN_DIR)/test_sort
	./$(BIN_DIR)/test_sort

clean:
	rm -rf $(BIN_DIR) data/*.isam data/*.tabl data/.*.tmp data/.*.tabl