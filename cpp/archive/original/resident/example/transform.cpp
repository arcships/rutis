constexpr int transform(int x, int state) {
    return 2 * x + state;
}

static_assert(transform(0, 7) == 7);
