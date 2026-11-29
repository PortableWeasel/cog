# Library changes

Start at the owning library’s `include/cog/` contract. Follow its target in `CMakeLists.txt` to find the implementation and the tests that actually link it. Some runtime sources also have similarly named CLI compatibility files.

For a public change, trace one successful call and its failure path through the consuming library or frontend. Specify ownership, the lifetime of borrowed views, and what a caller receives on short capacity or retry. Use the header smoke target and the affected consumer tests in addition to the module tests.
