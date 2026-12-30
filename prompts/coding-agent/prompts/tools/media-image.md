# media.image

Create and edit images into files. Async; prints a concise summary unless `silent=True`, and shows generated images inline.

Every method returns a dict `{ files: [{ path, size, contentType?, field?, width?, height? }], model, provider?, text?, adjustments? }`.
- File inputs (`images`, `references`) accept a local path, `PathLike`, `{"path": …}` (e.g. `res["files"][0]`), `https://` URL, or data URI.
- `output_path`: file path, or directory ending in `/`; omit for a temp directory. Extra outputs are numbered beside a file path. The extension of a file path selects the output format (PNG, JPEG or WebP).
- Common options on all methods: `model`, `output_path`, `silent`.
- Minor mismatches (aspect separators, bounds, aliases, unsupported optional knobs) are healed automatically and reported in `adjustments`.

## Generate & Edit

- `media.image.gen(prompt, **options)`: text-to-image.
  - Options: `aspect_ratio` (`"1:1"`, `"16:9"`, `"9:16"`, `"4:3"`, `"3:4"`, `"3:2"`, `"2:3"`), `size` (`"WIDTHxHEIGHT"`), `count`, `output_format` (`"png"`/`"jpeg"`/`"webp"`), `style`, `model`, `output_path`.
  - Text inside images: ask for `"sharp, legible, correctly spelled"` and keep it short.
- `media.image.edit(images, prompt, **options)`: edit or remix one or more images (`images` may be one input or a list).
  - Multiple references: refer to them in `prompt` as `Image 1`, `Image 2`, etc.
  - Options: same as `gen`, plus `references` (secondary style/character refs).
{% if image_model_required %}
- `model` is required on `gen` and `edit` (no default image role is configured).
{% else %}
- Omit `model` for the default image role; pass a catalog selector `provider/model-id` to choose a specific configured model (Gemini, GPT-Image, Codex hosted, xAI, OpenRouter, ...). Knobs these models lack (e.g. `seed`, `steps`, `negative_prompt`, `resolution`) are dropped and reported in `adjustments`.
{% endif %}

```py
img = (await media.image.gen("red ceramic teapot on walnut table", aspect_ratio="16:9", output_path="teapot.png"))["files"][0]
await media.image.edit(img, "change glaze to cobalt blue", output_path="teapot-blue.png")
```
