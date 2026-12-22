# SPDX-License-Identifier: BSD-2-Clause-Patent
"""UEFI boot menu configuration generation and updates for unixnu.toml."""

from .config import (
    DEFAULT_FALLBACK_TIMEOUT,
    DEFAULT_MULTI_TIMEOUT,
    LAYOUTS,
    SYSTEM_ORDER,
    LinuxEntry,
    MacosEntry,
    generate_unixnu_toml,
    parse_unixnu_toml,
    set_default_system,
)

__all__ = [
    "DEFAULT_FALLBACK_TIMEOUT",
    "DEFAULT_MULTI_TIMEOUT",
    "LAYOUTS",
    "SYSTEM_ORDER",
    "LinuxEntry",
    "MacosEntry",
    "generate_unixnu_toml",
    "parse_unixnu_toml",
    "set_default_system",
]
