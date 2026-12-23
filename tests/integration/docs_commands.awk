# Copyright (c) 2026 C. Klukas. All rights reserved.
# SPDX-License-Identifier: MIT
#
# Finds this project's own command lines in Markdown, in fenced blocks and in
# inline code, and prints each as
#   #@ FILE:LINE
#   PROGRAM
#   ARGUMENT
#   ...
#   #.
# Continued lines are joined, sudo and environment settings are dropped,
# redirections and comments too.  "a|b" in a synopsis gives one command per
# alternative, and "[...]" marks what is optional.  A "..." on its own stands for
# arguments the text leaves out.
BEGIN {
  count = split("ckgit ckgit-admin ck-git-hostingd ck-git-shell ck-ci-runnerd ck-git-runner ck-pagesd ckdocs", list, " ")
  for (i = 1; i <= count; i++) ours[list[i]] = 1
}
FNR == 1 { fence = ""; joined = "" }
{
  line = $0
  if (match(line, /^[ \t]*(```+|~~~+)/)) {
    marker = substr(line, RSTART, RLENGTH); gsub(/[ \t]/, "", marker)
    if (fence == "") {
      fence = marker; language = substr(line, RSTART + RLENGTH); gsub(/[ \t].*/, "", language)
      shell = (language == "" || language ~ /^(sh|bash|shell|console|text|powershell)$/)
      joined = ""; next
    }
    if (substr(marker, 1, length(fence)) == fence) { fence = ""; joined = ""; next }
  }
  if (fence != "") {
    if (!shell) next
    if (joined == "") start = FNR
    continued = (language == "powershell") ? sub(/`[ \t]*$/, "", line) : sub(/\\[ \t]*$/, "", line)
    joined = joined " " line
    if (continued) next
    commands(joined, FILENAME ":" start)
    joined = ""
    next
  }
  while (match(line, /`[^`]+`/)) {
    code = substr(line, RSTART + 1, RLENGTH - 2); line = substr(line, RSTART + RLENGTH)
    # A name alone, or one in running text, says nothing about its options.
    if (code ~ / -/) commands(code, FILENAME ":" FNR)
  }
}

# Splits a line into words the way a shell does, as far as documentation needs.
function commands(text, where,    i, c, quote, word, has, n, words, synopsis) {
  gsub(/<[A-Za-z][A-Za-z0-9_ -]*>/, "PLACEHOLDER", text)
  gsub(/…/, "...", text)
  synopsis = (text ~ /\[(-|[A-Z])|\((-|[A-Z])/)
  if (synopsis) gsub(/[][()]|\.\.\./, " ", text)
  n = 0; word = ""; has = 0; quote = ""
  for (i = 1; i <= length(text); i++) {
    c = substr(text, i, 1)
    if (quote != "") {
      if (c == quote) quote = ""; else word = word c
      continue
    }
    if (c == "'" || c == "\"") { quote = c; has = 1; continue }
    if (c == " " || c == "\t") { if (has || word != "") words[++n] = word; word = ""; has = 0; continue }
    if (c == "#" && word == "" && !has) break
    if (c == "(" || c == ")" || c == ";" || c == "&" || (c == "|" && !synopsis)) {
      if (has || word != "") words[++n] = word
      word = ""; has = 0
      simple(words, n, where); n = 0
      continue
    }
    if (c == ">" || c == "<") {
      if (word !~ /^[0-9]$/ && (has || word != "")) words[++n] = word
      word = ""; has = 0
      while (substr(text, i + 1, 1) ~ /[>& ]/) i++
      while (i < length(text) && substr(text, i + 1, 1) !~ /[ \t;|&)]/) i++
      continue
    }
    word = word c
  }
  if (has || word != "") words[++n] = word
  simple(words, n, where)
}

function simple(words, n, where,    i, program, alternatives, most, round, parts, k, word) {
  i = 1
  while (i <= n) {
    if (words[i] ~ /^[A-Za-z_][A-Za-z0-9_]*=/ || words[i] ~ /^(sudo|exec|if|then|do|while|!|\$|PS>|source|\.|&)$/) { i++; continue }
    if (words[i] == "-u" && words[i - 1] == "sudo") { i += 2; continue }
    break
  }
  if (i > n) return
  program = words[i]
  gsub(/\\/, "/", program); sub(/.*\//, "", program); sub(/\.exe$/, "", program)
  if (!(program in ours)) return
  most = 1
  for (k = i + 1; k <= n; k++) if (words[k] ~ /[^|]\|[^|]/) { alternatives = split(words[k], parts, "|"); if (alternatives > most) most = alternatives }
  for (round = 1; round <= most; round++) {
    print "#@ " where
    print program
    for (k = i + 1; k <= n; k++) {
      word = words[k]
      if (word == "|" || word == "...") continue
      if (word ~ /[^|]\|[^|]/) { alternatives = split(word, parts, "|"); word = parts[round <= alternatives ? round : alternatives] }
      gsub(/\n/, " ", word)
      print word
    }
    print "#."
  }
}
