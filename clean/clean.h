#ifndef HAVEN_CLEAN_H
#define HAVEN_CLEAN_H

/*
 * SmartClean module entry point (Owned by Developer B).
 * Invoked when user runs `smartclean [flags] [target_dir]`.
 */
int smartclean_cmd_main(int argc, char **argv);

#endif /* HAVEN_CLEAN_H */
