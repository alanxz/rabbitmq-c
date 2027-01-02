# Security Policy

## Supported Versions

Only the [latest stable release](https://github.com/alanxz/rabbitmq-c/releases/latest)
of `rabbitmq-c` is supported for security updates.

Security fixes are developed on the `master` branch and included in the next
release; older releases do not receive backports. If you consume `rabbitmq-c`
through an OS distribution or third-party package manager (such as Debian,
Ubuntu, Fedora, RHEL, or vcpkg), please check with your distribution or package
maintainer for backported fixes.

## Reporting a Vulnerability

Please report suspected security vulnerabilities privately using
[GitHub Private Vulnerability Reporting](https://github.com/alanxz/rabbitmq-c/security/advisories/new).

**Please do not open a public GitHub issue, pull request, or mailing list post
for a suspected security vulnerability.**

To help us reproduce and triage your report, please include:

- The affected `rabbitmq-c` version or git commit
- Your operating system, architecture, compiler, and OpenSSL version (if
  TLS/SSL-related)
- A clear description of the issue and its security impact (e.g., memory
  corruption, crash/DoS, TLS verification bypass, or information disclosure)
- A minimal reproducer or proof of concept (e.g., a small test program, crafted
  AMQP frames, or fuzzing input)
- Relevant build flags, stack traces, or sanitizer output (ASan, UBSan,
  Valgrind), if available
- Any suggested fix or workaround (optional)

## Scope and Threat Model

### In Scope

- The `librabbitmq` C library (`include/`, `librabbitmq/`)
- The `librabbitmq-tools` command-line utilities (`tools/`: `amqp-publish`,
  `amqp-get`, `amqp-consume`, `amqp-declare-queue`, `amqp-delete-queue`)

In general, we treat bugs as security vulnerabilities when an untrusted or
compromised AMQP server, a network attacker, or untrusted AMQP messages,
headers, or properties can trigger memory-safety issues (buffer overflows or
over-reads, use-after-free, integer overflows), remote denial of service, or
authentication/TLS verification bypasses.

### Out of Scope

The following are generally not treated as security vulnerabilities or eligible
for CVEs (though regular bug reports and hardening pull requests are welcome via
standard GitHub issues):

- Example programs (`examples/`), test suites (`tests/`), and fuzzing harnesses
  (`fuzz/`)
- C caller API misuse, including passing `NULL`, invalid, or dangling pointers
  where not permitted by the API, supplying incorrect buffer lengths, or
  violating documented object/buffer lifetimes (such as the encoded buffer
  passed to `amqp_decode_table`)
- Thread-safety violations, such as sharing an `amqp_connection_state_t`,
  socket, or channel across threads without external synchronization (see the
  [Threading](https://github.com/alanxz/rabbitmq-c/blob/master/README.md#threading)
  section of `README.md`)
- Insecure application configuration, such as explicitly disabling TLS peer or
  hostname verification
- Local out-of-memory (OOM) or allocation failures not triggered by untrusted
  remote input
- Vulnerabilities in third-party dependencies (such as OpenSSL or POpt), unless
  caused by how `rabbitmq-c` uses them
- Vulnerabilities in the RabbitMQ broker/server itself — please report those
  through [RabbitMQ's security policy](https://github.com/rabbitmq/rabbitmq-server/security/policy)

## Response and Disclosure Process

- **Acknowledgement and triage:** `rabbitmq-c` is maintained on a best-effort
  volunteer basis. We aim to acknowledge new vulnerability reports within **14
  days** and follow up as we investigate.
- **Collaboration and fix:** For confirmed vulnerabilities, we collaborate
  privately within the GitHub Security Advisory (and a temporary private fork
  when helpful) to develop and verify a fix.
- **Coordinated disclosure:** We follow a **90-day** coordinated disclosure
  window from the initial report, adjustable by mutual agreement (for example,
  to coordinate a release or give downstream distributions time to patch).
  Please keep vulnerability details confidential until a fix is released or the
  disclosure window elapses.
- **Advisories and CVEs:** Once a fix is released, we publish a
  [GitHub Security Advisory](https://github.com/alanxz/rabbitmq-c/security/advisories)
  and, when warranted, request a CVE through GitHub's CNA.
- **Credit:** Reporters who wish to be credited will be acknowledged in the
  published GitHub Security Advisory and in
  [ChangeLog.md](https://github.com/alanxz/rabbitmq-c/blob/master/ChangeLog.md).
- **Bug bounty:** `rabbitmq-c` is a volunteer-maintained open-source project and
  does not offer a bug bounty program.
