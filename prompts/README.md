# System prompts

This directory contains optional system prompts for Cog profiles.
`coding-assistant.md` is a general prompt for working in a code repository.

To install it for the default settings directory, run from the repository root:

```sh
cog_settings_dir="${XDG_CONFIG_HOME:-$HOME/.config}/cog"
mkdir -p "$cog_settings_dir/prompts"
cp -i prompts/coding-assistant.md "$cog_settings_dir/prompts/coding-assistant.md"
```

Register the file and select it for a committed profile, replacing
`local-vllm` with the desired profile name:

```sh
cog config set prompts.coding-assistant.file prompts/coding-assistant.md
cog config set profiles.local-vllm.system-prompt coding-assistant
cog config changes
cog config commit
```

Use the installed `cog` executable or the `cog-cli` executable from a build.
The file path is relative to the settings directory. New sessions capture the
prompt in their instruction snapshot. Existing sessions retain their saved
instructions. See [CLI configuration](../applications/cog-cli/CONFIGURATION.md)
for profile selection and adoption of an instruction-free session.
