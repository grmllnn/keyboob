# Third-party notices

## Language data (trigrams + RU/EN word lists)

Files in `data/` (`trigrams_ru.json`, `trigrams_en.json`, `words_ru.json`,
`words_en.json`) come from **keyswitcher**
(<https://github.com/graninilya/keyswitcher>), MIT licensed.

```
MIT License

Copyright (c) 2026 Ilya Granin

Permission is hereby granted, free of charge, to any person obtaining a copy
of this software and associated documentation files (the "Software"), to deal
in the Software without restriction, including without limitation the rights
to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
copies of the Software, and to permit persons to whom the Software is
furnished to do so, subject to the following conditions:

The above copyright notice and this permission notice shall be included in all
copies or substantial portions of the Software.

THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND...
```

> Optional later: generate a trigram model from an open corpus (wordfreq /
> FrequencyWords) and drop this dependency.

## Speech recognition (optional, `keyboop-dictate` only)

Not shipped in this repository; linked or downloaded by whoever enables
dictation (`KEYBOOP_TINYASR_DIR`):

- **tinyasr**, code and `en-ru-uk` model (<https://github.com/dkaraush/tinyasr>),
  Apache License 2.0. Statically linked into `keyboop-dictate`.
- **Silero VAD** (<https://github.com/snakers4/silero-vad>), MIT licensed.
