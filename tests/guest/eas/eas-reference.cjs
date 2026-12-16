#!/usr/bin/env node
'use strict';
// Runs eas-cli's own makeProjectTarballAsync on a repository and prints the tarball path and time.
//   node eas-reference.cjs <eas-cli dir> <repo> git|novcs [--require-commit]
// Used by test_eas_prestage.cjs (equivalence) and `wsm-eas bench`.

const path = require('path');

async function reference(easCli, repo, mode, requireCommit = false) {
  const { makeProjectTarballAsync } = require(path.join(easCli, 'build', 'build', 'utils', 'repository.js'));
  let client;
  if (mode === 'novcs') {
    const NoVcs = require(path.join(easCli, 'build', 'vcs', 'clients', 'noVcs.js')).default;
    client = new NoVcs({ cwdOverride: repo });
  } else {
    const Git = require(path.join(easCli, 'build', 'vcs', 'clients', 'git.js')).default;
    client = new Git({ requireCommit, maybeCwdOverride: repo });
  }
  const t = Date.now();
  const r = await makeProjectTarballAsync(client);
  return { ...r, ms: Date.now() - t };
}

if (require.main === module) {
  const [easCli, repo, mode = 'git', flag] = process.argv.slice(2);
  reference(path.resolve(easCli), path.resolve(repo), mode, flag === '--require-commit')
    .then(r => console.log(JSON.stringify(r)))
    .catch(e => { console.error(e.stack || e.message); process.exit(1); });
}
module.exports = { reference };
