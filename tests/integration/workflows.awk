# Copyright (c) 2026 C. Klukas. All rights reserved.
# SPDX-License-Identifier: MIT
#
# Reads a GitHub workflow line by line, in the layout this project writes them
# (two spaces for each level), and reports what tests/integration/workflows.sh
# asks for.  The shell parts are written to SCRIPTS/NAME-LINE.
function report(line, text) { printf "%s:%d: %s\n", FILENAME, line, text; wrong = 1 }
function indent(text) { match(text, /^ */); return RLENGTH }
function finish_job() {
  if (job != "" && machine && !bounded) report(job_line, "job " job " has no timeout-minutes")
  job = ""; machine = 0; bounded = 0
}
function finish_script() {
  if (script != "") close(script)
  script = ""; body = -1
}
function shell_line(text, line) {
  if (text ~ /\$\{\{[^}]*(github\.(event|ref|head_ref|base_ref)|inputs\.|needs\.|steps\.)/)
    report(line, "a value from outside is written into a command; pass it through env")
  gsub(/\$\{\{[^}]*\}\}/, "VALUE", text)
  if (!powershell) print text >script
}
BEGIN { body = -1; name = FILENAME }
FNR == 1 { name = FILENAME; sub(/.*\//, "", name) }
{
  if (body >= 0) {
    if ($0 ~ /^ *$/ || indent($0) >= body) { shell_line(substr($0, body + 1), FNR); next }
    finish_script()
  }
}
/^ *#/ || /^ *$/ { next }
/\t/ { report(FNR, "a tab is not allowed in YAML") }
/^[^ ]/ { finish_job(); section = $1 }
/^permissions:/ { top_permissions = 1; if ($0 !~ /^permissions: *(\{\})?$/) report(FNR, "the workflow's own permissions are not listed one by one") }
section == "permissions:" && /^  / && $0 !~ /^  contents: read$/ { report(FNR, "the whole workflow gets more than contents: read; give it to the job that needs it") }
/^concurrency:/ { concurrency = 1 }
/^  [a-z_]+:/ && section == "on:" { trigger = $1; if (trigger != "workflow_call:") started = 1 }
section == "jobs:" && /^  [A-Za-z0-9_-]+:$/ { finish_job(); job = $1; sub(/:$/, "", job); job_line = FNR }
/^    runs-on:/ { machine = 1 }
/^    timeout-minutes: [0-9]+$/ { bounded = 1 }
/^        shell: pwsh$/ { powershell = 1 }
/^ *(- )?uses: / {
  action = $0; sub(/^ *(- )?uses: */, "", action)
  if (action ~ /^\.\//) {
    if ((getline ignored < substr(action, 3)) < 0) report(FNR, "there is no " action)
    close(substr(action, 3))
  } else if (action !~ /^[A-Za-z0-9_.\/-]+@[0-9a-f]+ # v[0-9.]+$/ || length(substr(action, index(action, "@") + 1, index(action, " ") - index(action, "@") - 1)) != 40)
    report(FNR, "an action is not fixed by its commit with the version beside it: " action)
}
/^ *(- )?run: / {
  text = $0; sub(/^ *(- )?run: */, "", text)
  script = SCRIPTS "/" name "-" FNR
  if (text ~ /^[|>]-?$/) { body = indent($0) + 2; if ($0 ~ /^ *- run:/) body += 2 }
  else { shell_line(text, FNR); finish_script() }
}
END {
  finish_script(); finish_job()
  if (!top_permissions) report(1, "the workflow does not limit its permissions")
  if (started && !concurrency) report(1, "the workflow has no concurrency group")
  exit wrong
}
