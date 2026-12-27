// After a pause in typing, gives a file's unsaved text to `cmakeplus ahead`.
const { spawn } = require('child_process');
const path = require('path');
const vscode = require('vscode');

const PAUSE_MS = 300;
const jobs = new Map(); // file -> { timer, child }

function stop(file) {
  const job = jobs.get(file);
  if (!job) return;
  clearTimeout(job.timer);
  if (job.child) job.child.kill(); // and the compiler with it
  jobs.delete(file);
}

function compile(document) {
  const file = document.fileName;
  if (!document.isDirty) return; // back to what is saved
  const program = vscode.workspace.getConfiguration('cmakeplus').get('path');
  const child = spawn(program, ['ahead', file],
    { cwd: path.dirname(file), stdio: ['pipe', 'ignore', 'ignore'], windowsHide: true });
  const job = { child };
  jobs.set(file, job);
  const ended = () => { if (jobs.get(file) === job) jobs.delete(file); };
  child.on('error', ended); // no cmakeplus: nothing is compiled ahead
  child.on('exit', ended);
  child.stdin.on('error', () => {});
  child.stdin.end(document.getText());
}

function changed({ document, contentChanges }) {
  if (contentChanges.length === 0 || document.uri.scheme !== 'file' || !['c', 'cpp'].includes(document.languageId)) return;
  if (!vscode.workspace.getConfiguration('cmakeplus').get('ahead')) return;
  stop(document.fileName);
  jobs.set(document.fileName, { timer: setTimeout(() => compile(document), PAUSE_MS) });
}

exports.activate = (context) => {
  context.subscriptions.push(
    vscode.workspace.onDidChangeTextDocument(changed),
    vscode.workspace.onDidCloseTextDocument((document) => stop(document.fileName)));
};
exports.deactivate = () => [...jobs.keys()].forEach(stop);
