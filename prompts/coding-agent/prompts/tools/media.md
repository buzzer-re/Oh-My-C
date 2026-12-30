Use `await media.image.<action>(…)` in eval. Read the topic first:
- `media.image`: gen, edit → `help://eval/media.image`

Methods take positional arguments and snake_case keyword options.

- File inputs: a path, `Path`, HTTPS URL, or a previous result's `files[0]`.
- `output_path`: file or `dir/`; omit for a temporary directory. Use the actual returned path; the extension follows the format produced.
- Every action returns a dict `{ files: [{ path, size, contentType?, field? }], model, provider?, text?, adjustments? }`. `silent=True` suppresses the printed summary, not images or errors.
- Use `model` to pin a model; otherwise the action selects one for the inputs. `adjustments` records what was changed or dropped from the request.
