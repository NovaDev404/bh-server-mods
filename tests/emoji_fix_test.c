#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define EMOJIFIX_TEST
#include "../critical_patches/emoji_fix.c"

static void expect_equal(const char *label, const unsigned char *input,
                         size_t input_length, const char *expected,
                         bool json_mode) {
    size_t output_length = 0;
    bool changed = false;
    unsigned char *output = EF_Normalise(
        input, input_length, &output_length, &changed, json_mode);
    assert(output != NULL);
    if (output_length != strlen(expected) ||
        memcmp(output, expected, output_length) != 0) {
        fprintf(stderr, "%s failed: got %zu bytes ", label, output_length);
        fwrite(output, 1, output_length, stderr);
        fprintf(stderr, " expected %zu bytes ", strlen(expected));
        fwrite(expected, 1, strlen(expected), stderr);
        fputc('\n', stderr);
        abort();
    }
    free(output);
    (void)changed;
}

int main(void) {
    expect_equal("surrogate-pair", (const unsigned char *)"Hello \\UD83D\\UDE42",
                 strlen("Hello \\UD83D\\UDE42"), "Hello 🙂", false);
    expect_equal("bmp-escape", (const unsigned char *)"\\U263A",
                 strlen("\\U263A"), "☺", false);
    expect_equal("eight-digit-bmp-escape",
                 (const unsigned char *)"\\U0000263A",
                 strlen("\\U0000263A"), "☺", false);
    expect_equal("lowercase-unicode-escape", (const unsigned char *)"\\u263A",
                 strlen("\\u263A"), "☺", false);
    expect_equal("scalar-escape", (const unsigned char *)"\\U0001F642",
                 strlen("\\U0001F642"), "🙂", false);
    expect_equal("zwj-sequence",
                 (const unsigned char *)"\\U0001F469\\U200D\\U0001F4BB",
                 strlen("\\U0001F469\\U200D\\U0001F4BB"), "👩‍💻", false);
    expect_equal("variation-selector",
                 (const unsigned char *)"\\U2764\\UFE0F",
                 strlen("\\U2764\\UFE0F"), "❤️", false);
    expect_equal("valid-unicode-preserved",
                 (const unsigned char *)"🙂 👨‍👩‍👧‍👦 🇦🇺 ❤️",
                 strlen("🙂 👨‍👩‍👧‍👦 🇦🇺 ❤️"), "🙂 👨‍👩‍👧‍👦 🇦🇺 ❤️", false);
    expect_equal("escaped-literal-preserved",
                 (const unsigned char *)"Keep \\\\UD83D\\\\UDE42",
                 strlen("Keep \\\\UD83D\\\\UDE42"),
                 "Keep \\\\UD83D\\\\UDE42", false);
    expect_equal("unpaired-surrogate-preserved",
                 (const unsigned char *)"\\UD83D", strlen("\\UD83D"),
                 "\\UD83D", false);

    const char json_input[] = "{\"text\":\"\\UD83D\\UDE42\"}";
    const char json_expected[] = "{\"text\":\"" "\\" "uD83D" "\\" "uDE42\"}";
    expect_equal("json-surrogate-pair", (const unsigned char *)json_input,
                 strlen(json_input), json_expected, true);
    const char json_literal[] = "{\"text\":\"\\\\UD83D\\\\UDE42\"}";
    expect_equal("json-literal-backslash", (const unsigned char *)json_literal,
                 strlen(json_literal), json_literal, true);
    expect_equal("json-eight-digit", (const unsigned char *)"{\"text\":\"\\U0001F642\"}",
                 strlen("{\"text\":\"\\U0001F642\"}"),
                 "{\"text\":\"🙂\"}", true);

    const unsigned char malformed[] = {'x', ' ', 0xf0, 0x28, 0x8c, 0x28};
    expect_equal("invalid-utf8-replaced", malformed, sizeof(malformed),
                 "x �(�(", false);
    const unsigned char malformed_json[] = {
        '{', '"', 'x', '"', ':', '"', 0xf0, 0x28, 0x8c, 0x28, '"', '}'
    };
    expect_equal("invalid-json-utf8-replaced", malformed_json,
                 sizeof(malformed_json), "{\"x\":\"�(�(\"}", true);

    puts("EmojiFix tests passed.");
    return 0;
}
