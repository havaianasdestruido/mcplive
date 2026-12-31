# Isolated config

Component name `mcplive` + org `ultimate.quack` makes QStandardPaths/KConfig use mcplive dirs (config/cache/data) separate from upstream kdenlive. Integration must audit hardcoded `kdenliverc`/share paths (a15) and rename rc file; settings are not shared. Optional import: see a14.
