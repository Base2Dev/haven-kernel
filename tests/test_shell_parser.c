#include "shell/parser.h"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/*
 * Unit tests for shell/parser.c (no processes, signals, or filesystem IO).
 */

static void test_basic_and_blank(void) {
    haven_pipeline_t p;
    char err[128];

    assert(parser_parse("   \t  \n", 0, &p, err, sizeof(err)) == 0);
    assert(p.cmd_count == 0);
    parser_free_pipeline(&p);

    assert(parser_parse("   # just a comment\n", 0, &p, err, sizeof(err)) == 0);
    assert(p.cmd_count == 0);
    parser_free_pipeline(&p);

    assert(parser_parse("ls -la /tmp # list tmp\n", 0, &p, err, sizeof(err)) == 0);
    assert(p.cmd_count == 1);
    assert(!p.background);
    assert(p.cmds[0].argc == 3);
    assert(strcmp(p.cmds[0].argv[0], "ls") == 0);
    assert(strcmp(p.cmds[0].argv[1], "-la") == 0);
    assert(strcmp(p.cmds[0].argv[2], "/tmp") == 0);
    assert(p.cmds[0].argv[3] == NULL);
    parser_free_pipeline(&p);

    /* '#' inside a word is NOT a comment */
    assert(parser_parse("echo foo#bar", 0, &p, err, sizeof(err)) == 0);
    assert(p.cmds[0].argc == 2);
    assert(strcmp(p.cmds[0].argv[1], "foo#bar") == 0);
    parser_free_pipeline(&p);
}

static void test_quoting_escaping_and_env(void) {
    haven_pipeline_t p;
    char err[128];

    setenv("HAVEN_TEST_VAR", "kernel", 1);
    unsetenv("HAVEN_UNSET_VAR");

    assert(parser_parse("echo 'hello $HAVEN_TEST_VAR' \"hi $HAVEN_TEST_VAR\" \"\" $?", 42, &p, err,
                        sizeof(err)) == 0);
    assert(p.cmd_count == 1);
    assert(p.cmds[0].argc == 5);
    assert(strcmp(p.cmds[0].argv[0], "echo") == 0);
    assert(strcmp(p.cmds[0].argv[1], "hello $HAVEN_TEST_VAR") == 0);
    assert(strcmp(p.cmds[0].argv[2], "hi kernel") == 0);
    assert(strcmp(p.cmds[0].argv[3], "") == 0);
    assert(strcmp(p.cmds[0].argv[4], "42") == 0);
    parser_free_pipeline(&p);

    assert(parser_parse("echo ${HAVEN_TEST_VAR}_ok \\\"quoted\\\" a\\ b $HAVEN_UNSET_VAR", 0, &p,
                        err, sizeof(err)) == 0);
    assert(p.cmds[0].argc == 4);
    assert(strcmp(p.cmds[0].argv[1], "kernel_ok") == 0);
    assert(strcmp(p.cmds[0].argv[2], "\"quoted\"") == 0);
    assert(strcmp(p.cmds[0].argv[3], "a b") == 0);
    parser_free_pipeline(&p);

    assert(parser_parse("echo \"a\\\"b\\\\c\\$d\"", 0, &p, err, sizeof(err)) == 0);
    assert(strcmp(p.cmds[0].argv[1], "a\"b\\c$d") == 0);
    parser_free_pipeline(&p);
}

static void test_pipes_redirs_and_bg(void) {
    haven_pipeline_t p;
    char err[128];

    assert(parser_parse("cat<in.txt|grep -i \"foo bar\">>out.log 2>err.log&", 0, &p, err,
                        sizeof(err)) == 0);
    assert(p.background == true);
    assert(p.cmd_count == 2);

    assert(p.cmds[0].argc == 1);
    assert(strcmp(p.cmds[0].argv[0], "cat") == 0);
    assert(p.cmds[0].redir_count == 1);
    assert(p.cmds[0].redirs[0].type == REDIR_IN);
    assert(strcmp(p.cmds[0].redirs[0].path, "in.txt") == 0);

    assert(p.cmds[1].argc == 3);
    assert(strcmp(p.cmds[1].argv[0], "grep") == 0);
    assert(strcmp(p.cmds[1].argv[1], "-i") == 0);
    assert(strcmp(p.cmds[1].argv[2], "foo bar") == 0);
    assert(p.cmds[1].redir_count == 2);
    assert(p.cmds[1].redirs[0].type == REDIR_OUT_APP);
    assert(strcmp(p.cmds[1].redirs[0].path, "out.log") == 0);
    assert(p.cmds[1].redirs[1].type == REDIR_ERR_TRUNC);
    assert(strcmp(p.cmds[1].redirs[1].path, "err.log") == 0);
    parser_free_pipeline(&p);

    /* Ensure `echo 2 > out.txt` treats '2' as an argument, not 2> */
    assert(parser_parse("echo 2 > out.txt", 0, &p, err, sizeof(err)) == 0);
    assert(p.cmds[0].argc == 2);
    assert(strcmp(p.cmds[0].argv[1], "2") == 0);
    assert(p.cmds[0].redir_count == 1);
    assert(p.cmds[0].redirs[0].type == REDIR_OUT_TRUNC);
    assert(strcmp(p.cmds[0].redirs[0].path, "out.txt") == 0);
    parser_free_pipeline(&p);
}

static void test_syntax_errors(void) {
    haven_pipeline_t p;
    char err[128];

    assert(parser_parse("echo 'unterminated", 0, &p, err, sizeof(err)) < 0);
    assert(parser_parse("echo \"unterminated", 0, &p, err, sizeof(err)) < 0);
    assert(parser_parse("echo trailing\\", 0, &p, err, sizeof(err)) < 0);
    assert(parser_parse("| ls", 0, &p, err, sizeof(err)) < 0);
    assert(parser_parse("ls |", 0, &p, err, sizeof(err)) < 0);
    assert(parser_parse("ls | | wc", 0, &p, err, sizeof(err)) < 0);
    assert(parser_parse("cat <", 0, &p, err, sizeof(err)) < 0);
    assert(parser_parse("echo hi > | wc", 0, &p, err, sizeof(err)) < 0);
    assert(parser_parse("sleep 1 & ls", 0, &p, err, sizeof(err)) < 0);
    assert(parser_parse("echo ${}", 0, &p, err, sizeof(err)) < 0);
}

int main(void) {
    printf("[test_shell_parser] Running command parser unit tests...\n");
    test_basic_and_blank();
    test_quoting_escaping_and_env();
    test_pipes_redirs_and_bg();
    test_syntax_errors();
    printf("[test_shell_parser] All parser tests passed!\n");
    return 0;
}
