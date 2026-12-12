/^#+ / { blk = $0; c = 0 }
/conflicts with event/ { print ""; print blk; print "  " $0; c = 160; next }
c > 0 { if (index($0, "buf_E") > 0) print "  " $0; c-- }
