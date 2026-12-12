/* Host tests, no ESP-IDF or hardware required. */
#include "../firmware/main/command_line.h"
#include "../firmware/main/display_region.h"
#include "../firmware/main/screen_power.h"
#include <assert.h>
#include <stdio.h>

enum { W = 466, H = 466 };
static uint16_t frame[W * H];

static size_t check_region(display_region_t r)
{
    uint16_t chunk[4096];
    size_t pixels = 0;
    assert(!(r.x1 & 1) && !(r.y1 & 1) && (r.x2 & 1) && (r.y2 & 1));
    assert(r.x1 >= 0 && r.y1 >= 0 && r.x2 < W && r.y2 < H);
    for (int y = r.y1; y <= r.y2;) {
        int start = y;
        size_t bytes = display_pack_rows((uint8_t *)chunk, sizeof chunk, frame, W, &r, &y);
        assert(y > start && y <= r.y2 + 1 && bytes <= sizeof chunk && bytes % 4 == 0);
        size_t i = 0;
        for (int row = start; row < y; ++row)
            for (int x = r.x1; x <= r.x2; ++x)
                assert(chunk[i++] == frame[row * W + x]);
        assert(bytes == i * sizeof(uint16_t));
        pixels += i;
    }
    assert(pixels == (size_t)(r.x2 - r.x1 + 1) * (r.y2 - r.y1 + 1));
    return pixels * sizeof(uint16_t);
}

static void test_display(void)
{
    for (int i = 0; i < W * H; ++i) frame[i] = (uint16_t)(i * 31);
    display_region_t r = {W, H, -1, -1};
    display_include(&r, 221, 203, 264, 230);
    assert(check_region(r) == 46 * 30 * 2);
    display_include(&r, 465, 465, 465, 465);
    assert(r.x1 == 220 && r.y1 == 202 && r.x2 == 465 && r.y2 == 465);
    check_region(r);
    display_include(&r, 0, 0, 0, 0);
    assert(check_region(r) == W * H * 2);
    for (int x = 0; x < W; ++x) {
        r = (display_region_t){W, H, -1, -1};
        display_include(&r, x, 1, W - 1, H - 1);
        check_region(r);
    }
}

static void test_power(void)
{
    for (int p = 10; p <= 100; ++p) {
        assert(screen_brightness(p, 0, true) == 0);
        assert(screen_brightness(p, 100, false) == p);
        assert(screen_brightness(p, 100, true) == (p < 55 ? p : 55));
        assert(screen_brightness(p, 45, true) <= screen_brightness(p, 45, false));
    }
    screen_usage_t usage = {.lit = true};
    for (int ms = 20; ms < 30000; ms += 20)
        assert(screen_usage_sample(&usage, ms * 1000, true) == -1);
    for (int ms = 30000; ms < 60000; ms += 200)
        assert(screen_usage_sample(&usage, ms * 1000, false) == -1);
    assert(screen_usage_sample(&usage, 60000000, false) == 50);
    assert(screen_usage_sample(&usage, 120000000, true) == 0);
    assert(screen_usage_sample(&usage, 180000000, true) == 100);
}

static void test_commands(void)
{
    command_line_t line = {0};
    for (int i = 0; i < COMMAND_CAP - 1; ++i) assert(!command_feed(&line, 'a'));
    assert(!command_feed(&line, '\r'));
    assert(strlen(command_feed(&line, '\n')) == COMMAND_CAP - 1);
    for (int i = 0; i < COMMAND_CAP + 16; ++i) assert(!command_feed(&line, 'b'));
    assert(!command_feed(&line, '\n'));
    const char *s = "aiask Привет";
    for (const char *c = s; *c; ++c) assert(!command_feed(&line, (unsigned char)*c));
    assert(!strcmp(command_feed(&line, '\n'), s));
}

int main(void)
{
    test_display();
    test_power();
    test_commands();
    puts("Display, power and command tests passed.");
    return 0;
}
