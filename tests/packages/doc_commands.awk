# Copyright (c) 2026 C. Klukas. All rights reserved.
# SPDX-License-Identifier: MIT
#
# Prints the shell commands a guide tells its reader to run, each block after a
# line "#@ server" or "#@ workstation".  The paragraph before a block must name
# the place ("On the server", "On your workstation"); one that names none is
# "#@ unknown".  Blocks indented under a list item are one platform's
# alternative and are left out.
function place(text) {
  text = tolower(text)
  gsub(/[ \n]+/, " ", text)
  if (match(text, /.*on your workstation/)) workstation = RLENGTH; else workstation = 0
  if (match(text, /.*on the server/)) server = RLENGTH; else server = 0
  if (workstation == 0 && server == 0) return "unknown"
  return workstation > server ? "workstation" : "server"
}
/^```/ {
  if (block != "") { block = ""; paragraph = ""; next }
  block = ($0 == "```sh" ? "sh" : "other")
  if (block == "sh") print "#@ " place(paragraph)
  next
}
block == "sh" { print; next }
block != "" { next }
/^$/ { ended = 1; next }
{ if (ended) paragraph = ""; ended = 0; paragraph = paragraph "\n" $0 }
