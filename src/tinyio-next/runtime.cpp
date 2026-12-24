#include "tinyio-next/runtime.hpp"

#include "tinyio-next/context.hpp"
#include "tinyio-next/todo.hpp"

namespace tinyio::next {

// Step 5

Runtime::Runtime(RuntimeConfig config)
    : stacks_(config.max_fibers, config.stack_size), fibers_(config.max_fibers) {
    todo("Runtime::Runtime");
}

// What should happen if a fiber is still suspended here?
Runtime::~Runtime() = default;

bool Runtime::Spawn(std::move_only_function<void()>) { todo("Runtime::spawn"); }
void Runtime::Run() { todo("Runtime::run"); }
void Runtime::Yield() { todo("Runtime::yield"); }
void Runtime::Resume(Fiber*) { todo("Runtime::resume"); }
void Runtime::Suspend() { todo("Runtime::suspend"); }
void Runtime::Recycle(Fiber*) { todo("Runtime::recycle"); }

// Step 7

Result<unsigned> Runtime::read(int, void*, unsigned, off_t) { todo("Runtime::read"); }
Result<unsigned> Runtime::write(int, const void*, unsigned, off_t) { todo("Runtime::write"); }
Result<void> Runtime::fdatasync(int) { todo("Runtime::fdatasync"); }

}  // namespace tinyio::next
