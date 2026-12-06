# Starter role profiles

This bundle adds Explore, Implement, Review and Verify for the existing
`local-vllm` and `openrouter-deepseek` model connections. The profiles are
named `local-explore`, `local-implement`, `local-review`, `local-verify`
and the corresponding `openrouter-*` variants. Use a provider variant when
launching a conversation or selecting a named child profile.

| Role | Workspace tools |
|---|---|
| Explore | Read and search |
| Implement | Read, search, edit and run commands |
| Review | Read and search |
| Verify | Read, search and run commands |

Verify's instructions ask it to leave source files untouched. A shell command
can still write files within the workspace. Explore and Review have neither
the file edit tool nor shell execution.

Run `python3 install.py SETTINGS_DIRECTORY WORKSPACE --cog /path/to/cog` to
install the definitions and workspace skills. Both base profiles must already
exist. For the DeepSeek V4 Flash offer it enables parallel tool calls when
Cog has no existing tool-call setting. The installer preserves the current default and checks for conflicts
before staging settings. It keeps credentials in their existing connections.

The four portable `SKILL.md` packages load on demand from
`.agents/skills` at the workspace root. Copy the package directories into
another workspace to use them there. New sessions discover the workspace
catalog. Saved sessions resume using their pinned instructions.

For phased implementation projects, copy the [phased-implementation skill](../workspace-skills/phased-implementation/SKILL.md) and its sibling `references/` directory together into `.agents/skills/phased-implementation/` in the workspace.
