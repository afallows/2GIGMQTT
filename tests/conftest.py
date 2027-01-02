"""Shared test setup; the Home Assistant tests need extra packages.

`python -m pytest tests` runs the model tests anywhere. The entity tests are
skipped unless `pytest-homeassistant-custom-component` is installed.
"""

from pathlib import Path
import sys

sys.path.insert(0, str(Path(__file__).parents[1]))


def pytest_configure(config) -> None:
    """Let the Home Assistant fixtures run without a pytest settings file."""
    if getattr(config.option, "asyncio_mode", "unset") is None:
        config.option.asyncio_mode = "auto"
