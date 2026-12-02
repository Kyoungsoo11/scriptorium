#!/usr/bin/env node
'use strict';

require('../src/cli')
  .main()
  .then(() => process.exit(process.exitCode ?? 0));
