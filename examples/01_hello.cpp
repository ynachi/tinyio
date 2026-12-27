#include "tinyio/tinyio.hpp"

int main() {
    tinyio::Runtime rt(tinyio::UringID{0}, {.max_fibers = 4});
    (void)rt.Spawn([] { TINYIO_LOG(info, "hello from tinyio"); });
    rt.Run({});
    return 0;
}
