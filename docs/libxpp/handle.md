# Handle

## Introduction

`handle.h` provides a single type alias:

```cpp
template <class Allocator>
using OwnedHandle = xpp::Own<void, Allocator>;
```

`xpp::OwnedHandle` pairs an opaque C handle with its release function. The wrapper stores the handle as `void*`.

## Usage

```cpp
#include <xpp/handle.h>
#include <x/base/event.h>

struct EventLoopDestroy {
    void deallocate(void* h, xpp::Layout) const noexcept {
        xEventLoopDestroy(static_cast<xEventLoop>(h));
    }
};

int main() {
    xpp::OwnedHandle<EventLoopDestroy> loop(xEventLoopCreate());
    return loop ? 0 : 1;
}
```

The allocator only needs a `deallocate(void*, Layout)` method — `allocate` is never called because handles come from the C API (e.g. `xEventLoopCreate`), not from the allocator. It typically casts to the correct handle type and calls the corresponding `xXxxDestroy` function. EBO applies — if the allocator is stateless, `sizeof(OwnedHandle<Allocator>) == sizeof(void*)`.
