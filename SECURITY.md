# Security

BloodKit Core is an experimental release for local evaluation. Use synthetic sessions and isolated hosts. Restrict access to signaling and metrics. Keep tenant signing keys, client tokens, call content and deployment configuration outside the repository.

Please [report a suspected vulnerability privately](https://github.com/HumanaizeAI/bloodkit-core/security/advisories/new). Include the affected version, expected behavior, impact and a minimal example with synthetic data. Exclude personal information, access tokens, private addresses and unredacted traces. Avoid public issues for sensitive reports.

The release check inspects files in the Git index. It rejects unexpected key material, local identifiers and new Gitleaks matches. Exact test examples are reviewed by file, rule and line digest. Automated checks complement manual inspection.
