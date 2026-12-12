/^#+ / { if (n != "") emit(); n = $0; st=""; ec="-"; wl="-"; as=""; cmd=""; next }
/^CMD: / { cmd = substr($0, 6) }
/No errors were detected/ { if (st == "") st = "PASS" }
/Non-atomic race|Data race/ { if (st == "") { st = "FAIL_RACE"; as = $0 } }
/Assertion violation:/ { if (st == "") { st = "FAIL_ASSERT"; as = $0 } }
/^Error: / { if (st == "") { st = "FAIL_ERR"; as = $0 } }
/Number of complete executions explored:/ { ec = $NF }
/^EXIT=/ { ex = $0 }
/^WALL_MS=/ { wl = $0 }
END { if (n != "") emit() }
function emit() { printf "%s\n    execs=%s  %s  => %s\n", n, ec, wl, st }
