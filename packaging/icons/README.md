# App icon

Rendered from the Python app's single-sourced artwork
(`icons.app_icon()` in the Simple-Lossless-Video-Trimmer repo):

```sh
uv run python packaging/make_icon.py trimmer-SIZE.png SIZE
```

Committed as binaries here because this repo has no Qt to render them
at build time. Regenerate from the Python repo if the artwork changes.
