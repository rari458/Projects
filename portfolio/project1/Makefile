PRESET ?= release-bench

.PHONY: all rust-check rust-release cpp-config cpp-build cpp-test test clean

all: rust-release cpp-build

rust-check:
	cargo check --workspace

rust-release:
	RUSTFLAGS="-C target-cpu=native" cargo build --workspace --release

cpp-config:
	cmake --preset $(PRESET)

cpp-build: cpp-config
	cmake --build --preset $(PRESET)

cpp-test: cpp-build
	ctest --preset $(PRESET)

test:
	cargo test --workspace
	$(MAKE) PRESET=debug-asan cpp-test
	$(MAKE) PRESET=debug-tsan cpp-test

clean: 
	rm -rf build target
