#include "tinyio/tinyio.hpp"

int main() {
    tinyio::Runtime rt({.max_fibers = 4});
    rt.Run({});
    return 0;
}
