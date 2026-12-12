# Third-party notices

## BedrockTools

Parts of this project are derived from
[BedrockTools](https://github.com/QYCottage/BedrockTools) by RadiantByte,
licensed under the MIT License.

Used material:

- AArch64 signature patterns in `src/mod/Signatures.h`
  (`LevelRenderer::render`, `ActorRenderDispatcher::render`, `Actor::isPlayer`).
- Game structure offsets in `src/mod/GameOffsets.h`
  (`LevelRenderer::mLevelRendererPlayer`, `LevelRendererPlayer::mCamPos`,
  actor built-in component slots).

```
MIT License

Copyright (c) 2026 RadiantByte

Permission is hereby granted, free of charge, to any person obtaining a copy
of this software and associated documentation files (the "Software"), to deal
in the Software without restriction, including without limitation the rights
to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
copies of the Software, and to permit persons to whom the Software is
furnished to do so, subject to the following conditions:

The above copyright notice and this permission notice shall be included in all
copies or substantial portions of the Software.

THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
SOFTWARE.
```

## preloader-android

Build and runtime integration uses
[preloader-android](https://github.com/LiteLDev/preloader-android) (LGPL-3.0).
