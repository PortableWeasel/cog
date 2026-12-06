# Goals note template

Store as `docs/design/<name>-goals.md` (or the project's equivalent location). Update it whenever goals or the diagram change.

```markdown
# Goals: <system name>

## Intent
One paragraph: what the system does and who uses it.

## Actors and entry points
- <actor> -> <entry point: command, endpoint, class, CLI flag, ...>

## Inputs / outputs
- What enters, what comes out, and in what form.

## Constraints
Performance, platform, language version, allowed dependencies, style, licensing.

## Non-goals
Explicitly out of scope. Required: at least one item.

## Assumptions
Defaults picked for unresolved questions. Each entry names the question it resolves.

## Done criteria
Observable checklist items: commands that succeed, behaviors that hold, artifacts that exist.
Required: at least one item.
```
