---
name: diff-review
description: Review a code change for concrete defects, regressions, and missing verification.
---

# Diff review

1. Read the diff, relevant callers, and tests along the changed paths.
2. Check existing data, failure and retry paths, and changes to public behavior.
3. For each issue, give its severity, file location, triggering condition, and impact.
4. If the review found no concrete defect, state the coverage and any unverified paths.
