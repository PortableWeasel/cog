# Standalone proofs

Start with the selected proof’s README and build files. The top-level `pocs/CMakeLists.txt` lists the proofs wired into the main configure step and their opt-in switches. Other experiments carry their own build instructions.

Keep the experiment runnable on its own. When adopting a result, express the production contract in the owning library’s public header and exercise it through that library’s callers.
