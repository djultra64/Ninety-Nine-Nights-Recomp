"""Lossless reader/writer for the token format observed in N3 UI resources.

Inputs and outputs are byte strings: the original game can use legacy text
encodings. This module never opens or overwrites a game file itself.
"""

from __future__ import annotations

import struct
from typing import NamedTuple


MAX_SIZE = 128 * 1024 * 1024
MAX_TOKENS = 1_000_000
MAX_SOURCES = 4096
_TEXT_KINDS = frozenset((2, 3, 4))


class Token(NamedTuple):
    kind: int
    value: bytes | int
    line: int
    source_index: int


class Resource(NamedTuple):
    tokens: tuple[Token, ...]
    sources: tuple[bytes, ...]


class _Reader:
    def __init__(self, data: bytes):
        self.data = data
        self.offset = 0

    def read(self, size: int) -> bytes:
        if size < 0 or size > len(self.data) - self.offset:
            raise ValueError(f"truncated input at {self.offset}")
        result = self.data[self.offset:self.offset + size]
        self.offset += size
        return result

    def word(self) -> int:
        return struct.unpack(">I", self.read(4))[0]

    def text(self) -> bytes:
        raw = self.read(self.word())
        if not raw or raw[-1] != 0 or b"\0" in raw[:-1]:
            raise ValueError("string is not NUL-terminated or contains an embedded NUL")
        return raw[:-1]


def decode(data: bytes) -> Resource:
    if len(data) > MAX_SIZE:
        raise ValueError("resource exceeds maximum size")
    reader = _Reader(data)
    count = reader.word()
    if count > MAX_TOKENS or count > (len(data) - 4) // 16:
        raise ValueError("invalid token count")

    tokens = []
    for _ in range(count):
        kind = reader.word()
        if kind in _TEXT_KINDS:
            value = reader.text()
        elif kind == 5:
            value = reader.word()
        else:
            raise ValueError(f"unsupported token type {kind}")
        tokens.append(Token(kind, value, reader.word(), reader.word()))

    count_sources = reader.word()
    if count_sources > MAX_SOURCES:
        raise ValueError("invalid source count")
    sources = tuple(reader.text() for _ in range(count_sources))
    if any(token.source_index >= count_sources for token in tokens):
        raise ValueError("token source index is out of range")
    if reader.word() != 0 or reader.offset != len(data):
        raise ValueError("unexpected footer or trailing bytes")
    return Resource(tuple(tokens), sources)


def _word(value: int) -> bytes:
    if not isinstance(value, int) or not 0 <= value <= 0xFFFFFFFF:
        raise ValueError("integer cannot be represented as a 32-bit word")
    return struct.pack(">I", value)


def _text(value: bytes) -> bytes:
    if not isinstance(value, bytes) or b"\0" in value:
        raise ValueError("text must be bytes without embedded NUL")
    return _word(len(value) + 1) + value + b"\0"


def encode(resource: Resource) -> bytes:
    if len(resource.tokens) > MAX_TOKENS or len(resource.sources) > MAX_SOURCES:
        raise ValueError("resource exceeds count limits")
    parts = [_word(len(resource.tokens))]
    for token in resource.tokens:
        if token.source_index >= len(resource.sources) or token.source_index < 0:
            raise ValueError("token source index is out of range")
        parts.append(_word(token.kind))
        if token.kind in _TEXT_KINDS:
            parts.append(_text(token.value))
        elif token.kind == 5:
            parts.append(_word(token.value))
        else:
            raise ValueError(f"unsupported token type {token.kind}")
        parts.extend((_word(token.line), _word(token.source_index)))
    parts.append(_word(len(resource.sources)))
    parts.extend(_text(source) for source in resource.sources)
    parts.append(_word(0))
    result = b"".join(parts)
    if len(result) > MAX_SIZE:
        raise ValueError("resource exceeds maximum size")
    return result
