"""Base package of NAIM program skills.

A program skill is a class that inherits `Skill` or another skill. It gets
input only through its arguments and reaches files, knowledge, web pages,
devices and applications only through the context `ctx`.
"""

from ._context import Context, ContextError
from ._operations import EFFECTS
from ._skill import Result, Skill

__all__ = ["Context", "ContextError", "EFFECTS", "Result", "Skill"]
