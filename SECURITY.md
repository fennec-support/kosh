# Security policy

## Supported versions

Unless the maintainers announce an exception, only the `master` branch and
the latest release receive security fixes.

## Reporting a vulnerability

Report vulnerabilities privately through the [GitHub security advisory form](https://github.com/fennec-support/kosh/security/advisories/new).
Do not open a public issue.

The maintainers acknowledge reports. When a release includes a fix, they
publish the fix and its advisory together. They credit the reporter unless
the reporter asks them not to.

## In scope

- Memory safety, segmentation faults, address sanitizer alerts.
- Code execution during static or interactive inspection.
- Command or code injection from untrusted data.
- Restricted shell bypasses.
- Privilege retention and startup bypass failures.
- System file, atomic write, traversal, and IPC flaws.
- Terminal escape and bidirectional text injection.

## Out of scope

- Explicitly executed shell code.
- Caller-controlled user configuration or environment.
- Documented behavior.
