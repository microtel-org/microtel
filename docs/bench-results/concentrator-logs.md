# Concentrator logs memory

Measurements for [#570](https://github.com/microtel-org/microtel/issues/570)
on x86-64 Linux, Clang 22.1.8, libstdc++ 16, glibc 2.43, Release, without
sanitizers. The receiver allocates an arena for each decode.

## Decode arena

Bytes of arena, with the OTLP payload's size in brackets.

| Records | Minimal | No attribute | 2 attributes | 8 attributes | Integer array |
| ---: | ---: | ---: | ---: | ---: | ---: |
| 1 | 4,096 (29) | 4,096 (51) | 4,096 (69) | 4,096 (123) | 4,096 (81) |
| 8 | 4,096 (71) | 4,096 (249) | 4,096 (393) | 8,352 (825) | 4,928 (489) |
| 64 | 12,944 (409) | 12,944 (1,817) | 40,560 (2,969) | 73,344 (6,425) | 40,560 (3,737) |
| 256 | 73,344 (1,561) | 73,344 (7,193) | 106,128 (11,801) | 270,048 (25,627) | 171,696 (14,873) |
| 337 | 73,344 (2,047) | 73,344 (9,461) | 138,912 (15,527) | 335,616 (33,727) | 204,480 (19,573) |
| 512 | 106,128 (3,097) | 106,128 (14,361) | 204,480 (23,579) | 499,536 (51,227) | 302,832 (29,723) |

- **Minimal** is what a leaf with no clock sends for an empty body at no
  severity: six bytes a record.
- The other records have a time, an observed time, a severity and a two-byte
  body, or an array of eight integers as the body. Attributes are Boolean,
  with one-letter keys.

The figures include the 4,096-byte stack block and every additional block
requested by upb. They exclude the C++ result.

## The cap

The trace and metrics cap, `16 × max_payload_bytes + 16,384`, is too low for
minimal records under a small `max_payload_bytes`. The payload has to fit the
limit for this to matter: 337 minimal records fill 2 KiB, 512 take 3,097 bytes.

| `max_payload_bytes` | Shared cap | Minimal records that fit | Needed | Logs cap |
| ---: | ---: | ---: | ---: | ---: |
| 2,048 | 49,152 | 337 | 73,344 | 136,448 |
| 4,096 | 81,920 | 512 | 106,128 | 212,992 |
| 65,536 | 1,064,960 | 512 | 106,128 | 1,196,032 |

So logs add 256 bytes for each record the payload may hold: the smaller of
`max_log_records_per_payload` and `max_payload_bytes / 6`
(`sdk::LogsArenaCap`). With the defaults a decode may use 1,196,032 bytes, 12%
more than a trace one.

## Empty submessages

An empty ResourceLogs or ScopeLogs is two bytes on the wire. The figures are
glibc heap held by the decoded C++ result, with the default limits, before and
after the decoder bounded the number of ResourceLogs by
`max_log_records_per_payload` and stopped storing a ScopeLogs with no record.

| Payload | Bytes on the wire | Held before | Held after |
| --- | ---: | ---: | ---: |
| 13,000 empty ResourceLogs | 26,000 | 1,146,880 | 0 (`TooLarge`) |
| 13,000 empty ScopeLogs | 26,004 | 1,560,672 | 96 |
| 512 empty ResourceLogs | 1,024 | 45,072 | 45,072 |

The arena is the same before and after, 1,020,480 bytes for 13,000 of either:
upb has parsed the payload by then, and the cap above bounds it.

## Reproducing the arena table

Include `<iostream>` and run this probe in
[`otlp_logs_decoder_test.cpp`](../../tests/unit/wire/otlp_logs_decoder_test.cpp)
after the fixture helpers. The limit it decodes under is generous, so the
figures do not depend on the cap.

```cpp
TEST(Measure, Arena)
{
    const auto row = [](const char* what, int n, const std::vector<std::byte>& b)
    { std::cout << what << ' ' << n << ' ' << b.size() << ' ' << ArenaUse(b) << '\n'; };
    for (const int n : {1, 8, 64, 256, 337, 512})
    {
        row("minimal", n, MinimalLeafRecords(n));
        row("none", n, AttributedRecords(n, 0));
        row("two", n, AttributedRecords(n, 2));
        row("eight", n, AttributedRecords(n, 8));
        row("array", n, ArrayRecords(n));
    }
}
```
