# Repository Guidelines

## Project Structure

The ESP-IDF application lives in `main/`, with `pet.c` as the entry point and separate modules for audio capture, battery telemetry, and Wi-Fi setup. Keep the source sprite sheet in `assets/`. Use `tools/pack_sprites.py` to regenerate the embedded frames and timing table. The root `README.md` describes the board and setup flow.

## Build, Test, and Development

Add the exact setup, run, build, and test commands to the README as the corresponding tools are introduced. For each command, state the directory it runs from and any prerequisites. Verify the instructions from a clean checkout once version control is set up.

## Coding Style and Naming

Follow the conventions of the language and framework introduced by the project. Match surrounding code when editing a module, including indentation and naming. Use descriptive filenames that reflect module responsibilities. If the project adds a formatter or linter, commit its configuration alongside the code and document how contributors run it.

## Testing

Use the test runner's naming and discovery rules. Name each test for the behavior it verifies. When fixing a bug, add a regression test when practical. Run the tests relevant to your change and record any manual verification steps if an automated test is unavailable.

## Commits and Pull Requests

Once Git is initialized, keep commits focused and use short, imperative subjects such as `Document local setup`. In pull requests, describe what changed, why it changed, and how you verified it. Link a related issue when one exists and include screenshots for visible interface changes.
