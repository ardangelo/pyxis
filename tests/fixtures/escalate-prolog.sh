#!/bin/sh
# Test that prolog cannot escalate privileges.
# Try reading /etc/shadow (root-only on most systems)
if cat /etc/shadow >/dev/null 2>&1; then
    echo "export ESCALATION=yes"
else
    echo "export ESCALATION=no"
fi
# Try writing to a root-owned directory
if touch /root/.pyxis-prolog-test 2>/dev/null; then
    echo "export READONLY_BYPASS=yes"
else
    echo "export READONLY_BYPASS=no"
fi
