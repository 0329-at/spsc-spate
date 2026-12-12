/^#+ / { print ""; print $0 }
/^CMD: / { print "   " $0 }
/Non-atomic race|Assertion violation:|^Error: |Number of complete executions explored:|Total wall-clock time:/ { print "   " $0 }
