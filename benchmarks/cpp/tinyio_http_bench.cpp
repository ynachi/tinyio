#include "tinyio/tinyio.hpp"

int main() {
    tinyio::Runtime rt(tinyio::UringID{0}, {.max_fibers = 4});
    rt.Run({});
    return 0;
}
