"""Base class and result type of NAIM program skills."""

from __future__ import annotations

import json
from abc import ABC, abstractmethod
from dataclasses import dataclass, field
from typing import TYPE_CHECKING, Any, ClassVar

from ._operations import EFFECTS

if TYPE_CHECKING:
    from ._context import Context

STATUSES = frozenset({"ok", "error", "needs_input"})


@dataclass(frozen=True)
class Result:
    """The only output of a skill call."""

    status: str
    data: dict[str, Any] = field(default_factory=dict)
    evidence: list[dict[str, Any]] = field(default_factory=list)
    message: str = ""

    def __post_init__(self) -> None:
        if self.status not in STATUSES:
            raise ValueError(f"Unknown result status: {self.status}")
        if not isinstance(self.data, dict):
            raise TypeError("Result data must be a dictionary")
        if not isinstance(self.message, str):
            raise TypeError("Result message must be text")

    def to_json(self) -> dict[str, Any]:
        """Return the result as JSON data. Raise TypeError for other data."""
        value = {"status": self.status, "data": self.data,
                 "evidence": self.evidence, "message": self.message}
        json.dumps(value, allow_nan=False)
        return value


class Skill(ABC):
    """Base class of every program skill.

    The executor calls only `run`. A skill changes its behavior through
    `validate`, `execute` and `summarize`. It must not override `run`.
    """

    skill_id: ClassVar[str]
    effects: ClassVar[frozenset[str]] = frozenset({"none"})

    def run(self, args: dict[str, Any], ctx: Context) -> Result:
        """Template method. The executor calls only this method."""
        problem = self.validate(args)
        if problem:
            return Result(status="needs_input", message=problem)
        data = self.execute(args, ctx)
        return Result(status="ok", data=data, evidence=ctx.evidence(),
                      message=self.summarize(data))

    def validate(self, args: dict[str, Any]) -> str | None:
        """Return a short question to the user when the input is not enough."""
        return None

    @abstractmethod
    def execute(self, args: dict[str, Any], ctx: Context) -> dict[str, Any]:
        """Do the work and return the result data."""

    def summarize(self, data: dict[str, Any]) -> str:
        """Return one short line about the result."""
        return ""


def declared_effects(skill: type[Skill]) -> frozenset[str]:
    """Return the effects of a skill class, or raise ValueError."""
    effects = frozenset(skill.effects)
    unknown = effects - EFFECTS
    if unknown:
        raise ValueError(f"Unknown effects: {', '.join(sorted(unknown))}")
    return effects
