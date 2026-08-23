# App icon

Rendered from the Python reference app's single-sourced artwork:
`icons.app_icon()` in
[Simple-Lossless-Video-Trimmer-python](https://github.com/crustovsky/Simple-Lossless-Video-Trimmer-python),
using the `packaging/make_icon.py` script that lives in that repo (not
this one). From a checkout of the reference repo:

```sh
uv run python packaging/make_icon.py trimmer-SIZE.png SIZE
```

Committed as binaries here because this repo has no Qt to render them
at build time. The reference repo is archived; if the artwork ever
changes, regenerate from a local checkout (the render only needs
PySide6, which `uv run` provides there).
