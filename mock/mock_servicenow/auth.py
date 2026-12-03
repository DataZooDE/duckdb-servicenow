"""Basic and Bearer authentication against configured users and issued tokens."""

from __future__ import annotations

import base64
import secrets
import time
from dataclasses import dataclass, field


@dataclass
class AuthConfig:
    users: dict[str, str] = field(default_factory=lambda: {"admin": "mockpass"})
    tokens: dict[str, tuple[str, float]] = field(default_factory=dict)  # token -> (user, expires_at)

    def issue(self, user: str, ttl: int = 1800) -> str:
        tok = secrets.token_urlsafe(32)
        self.tokens[tok] = (user, time.time() + ttl)
        return tok

    def check(self, header: str | None) -> str | None:
        """Return the authenticated user name, or None."""
        if not header:
            return None
        scheme, _, cred = header.partition(" ")
        if scheme.lower() == "basic":
            try:
                user, _, pw = base64.b64decode(cred).decode().partition(":")
            except Exception:
                return None
            return user if self.users.get(user) == pw and user else None
        if scheme.lower() == "bearer":
            entry = self.tokens.get(cred.strip())
            if entry and entry[1] > time.time():
                return entry[0]
        return None
