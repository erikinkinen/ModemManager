/* -*- Mode: C; tab-width: 4; indent-tabs-mode: nil; c-basic-offset: 4 -*- */
/*
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details:
 *
 * Copyright (C) 2012 Aleksander Morgado <aleksander@gnu.org>
 */

#include <config.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>
#include <glib.h>
#include <glib-unix.h>

#include "mm-port-serial-at.h"
#include "mm-serial-parsers.h"
#include "mm-log-test.h"

typedef struct {
    const gchar *original;
    const gchar *without_echo;
} EchoRemovalTest;

typedef struct {
    const gchar *response;
    const gboolean found;
    const gboolean expected_error;
} ParseResponseTest;

static const EchoRemovalTest echo_removal_tests[] = {
    { "\r\n", "\r\n" },
    { "\r", "\r" },
    { "\n", "\n" },
    { "this is a string that ends just with <CR>\r", "this is a string that ends just with <CR>\r" },
    { "this is a string that ends just with <CR>\n", "this is a string that ends just with <CR>\n" },
    { "\r\nthis is valid", "\r\nthis is valid" },
    { "a\r\nthis is valid", "\r\nthis is valid" },
    { "a\r\n", "\r\n" },
    { "all this string is to be considered echo\r\n", "\r\n" },
    { "all this string is to be considered echo\r\nthis is valid", "\r\nthis is valid" },
    { "echo echo\r\nthis is valid\r\nand so is this", "\r\nthis is valid\r\nand so is this" },
    { "\r\nthis is valid\r\nand so is this", "\r\nthis is valid\r\nand so is this" },
    { "\r\nthis is valid\r\nand so is this\r\n", "\r\nthis is valid\r\nand so is this\r\n" },
    { "\nNO CARRIER\r\n", "\nNO CARRIER\r\n" },
    { "\nCONNECT\r\n", "\nCONNECT\r\n" },
};

static const ParseResponseTest parse_ok_tests[] = {
    { "\r\nOK\r\n", TRUE, FALSE},
    { "\r\nOK\r\n\r\n+CMTI: \"ME\",1\r\n", TRUE, FALSE},
    { "\r\nOK\r\n\r\n+CIEV: 7,1\r\n\r\n+CRING: VOICE\r\n\r\n+CLIP: \"+0123456789\",145,,,,0\r\n", TRUE, FALSE},
    { "\r\nUNKNOWN COMMAND\r\n", FALSE, FALSE}
};

static const ParseResponseTest parse_error_tests[] = {
    { "\r\nUNKNOWN COMMAND\r\n", FALSE, FALSE},
    { "\r\nERROR\r\n", TRUE, TRUE},
    { "\r\nERROR\r\n\r\noooops\r\n", TRUE, TRUE},
    { "\r\n+CME ERROR: raspberry\r\n", TRUE, TRUE},
    { "\r\n+CME ERROR: 123\r\n", TRUE, TRUE},
    { "\r\n+CME ERROR: \r\n", TRUE, TRUE},
    { "\r\n+CME ERROR:\r\n", FALSE, FALSE},
    { "\r\n+CMS ERROR: bananas\r\n", TRUE, TRUE},
    { "\r\n+CMS ERROR: 456\r\n", TRUE, TRUE},
    { "\r\n+CMS ERROR: \r\n", TRUE, TRUE},
    { "\r\n+CMS ERROR:\r\n", FALSE, FALSE},
    { "\r\nMODEM ERROR: 5\r\n", TRUE, TRUE},
    { "\r\nMODEM ERROR: apple\r\n", FALSE, FALSE},
    { "\r\nMODEM ERROR: \r\n", FALSE, FALSE},
    { "\r\nMODEM ERROR:\r\n", FALSE, FALSE},
    { "\r\nCOMMAND NOT SUPPORT\r\n", TRUE, TRUE},
    { "\r\nCOMMAND NOT SUPPORT\r\n\r\nSomething extra\r\n", TRUE, TRUE},
    { "\r\nNO CARRIER\r\n", TRUE, TRUE},
    { "\r\nNO CARRIER\r\n\r\nSomething extra\r\n", TRUE, TRUE},
    { "\r\nBUSY\r\n", TRUE, TRUE},
    { "\r\nBUSY\r\n\r\nSomething extra\r\n", TRUE, TRUE},
    { "\r\nNO ANSWER\r\n", TRUE, TRUE},
    { "\r\nNO ANSWER\r\n\r\nSomething extra\r\n", TRUE, TRUE},
    { "\r\nNO DIALTONE\r\n", TRUE, TRUE},
    { "\r\nNO DIALTONE\r\n\r\nSomething extra\r\n", TRUE, TRUE}
};

static void
at_serial_echo_removal (void)
{
    guint i;

    for (i = 0; i < G_N_ELEMENTS (echo_removal_tests); i++) {
        gpointer    parser;
        GByteArray *ba;

        /* Note that we add last NUL also to the byte array, so that we can compare
         * C strings later on */
        ba = g_byte_array_sized_new (strlen (echo_removal_tests[i].original) + 1);
        g_byte_array_prepend (ba,
                              (guint8 *)echo_removal_tests[i].original,
                              strlen (echo_removal_tests[i].original) + 1);

        parser = mm_serial_parser_v1_new ();
        mm_serial_parser_v1_remove_echo (parser, ba);
        mm_serial_parser_v1_destroy (parser);

        g_assert_cmpstr ((gchar *)ba->data, ==, echo_removal_tests[i].without_echo);

        g_byte_array_unref (ba);
    }
}

static void
_run_parse_test (const ParseResponseTest tests[], guint number_of_tests)
{
    guint i;
    gpointer parser;
    GError *error = NULL;
    gboolean found = FALSE;
    GString *response;

    for (i = 0; i < number_of_tests; i++) {
        parser = mm_serial_parser_v1_new ();
        response = g_string_new (tests[i].response);
        found = mm_serial_parser_v1_parse (parser, response, NULL, &error);
        mm_serial_parser_v1_destroy (parser);

        /* Verify if we expect a match or not */
        g_assert_cmpint (found, ==, tests[i].found);

        /* Error expected */
        if (tests[i].expected_error) {
            g_assert (error != NULL);
        }
        /* No error expected */
        else {
            g_assert_no_error (error);
        }

        g_string_free (response, TRUE);
        error = NULL ;
    }
}

static void
at_serial_parse_ok (void)
{
    _run_parse_test (parse_ok_tests, G_N_ELEMENTS(parse_ok_tests));
}

static void
at_serial_parse_error (void)
{
    _run_parse_test (parse_error_tests, G_N_ELEMENTS(parse_error_tests));
}

static void
at_serial_parse_call_end (void)
{
    static const struct {
        const gchar       *text;
        MMConnectionError  code;
    } results[] = {
        { "NO CARRIER",  MM_CONNECTION_ERROR_NO_CARRIER },
        { "BUSY",        MM_CONNECTION_ERROR_BUSY },
        { "NO ANSWER",   MM_CONNECTION_ERROR_NO_ANSWER },
        { "NO DIALTONE", MM_CONNECTION_ERROR_NO_DIALTONE },
    };
    gpointer parser;
    guint    i;

    parser = mm_serial_parser_v1_new ();
    for (i = 0; i < G_N_ELEMENTS (results); i++) {
        guint j;

        for (j = 0; j < 2; j++) {
            g_autoptr(GString) response = g_string_new (j ? "\n" : "\r\n");
            g_autoptr(GError)  error = NULL;

            g_string_append (response, results[i].text);
            g_string_append_c (response, '\r');
            g_assert_false (mm_serial_parser_v1_parse (parser, response, NULL, &error));
            g_assert_no_error (error);

            g_string_append_c (response, '\n');
            g_assert_true (mm_serial_parser_v1_parse (parser, response, NULL, &error));
            g_assert_error (error, MM_CONNECTION_ERROR, (gint) results[i].code);
        }
    }
    {
        g_autoptr(GString) response = g_string_new ("\r\n+TEST: BUSY\r\n");
        g_autoptr(GError)  error = NULL;

        g_assert_false (mm_serial_parser_v1_parse (parser, response, NULL, &error));
        g_assert_no_error (error);
    }
    mm_serial_parser_v1_destroy (parser);
}

typedef struct {
    gboolean allowed;
    guint    checks;
} CommandCheck;

typedef struct {
    GCancellable *cancellable;
    CommandCheck  cancelled;
    CommandCheck  stale;
    CommandCheck  valid;
    guint         writes;
    guint         completions;
} QueueTest;

static gboolean
command_allowed (gpointer user_data)
{
    CommandCheck *check = user_data;

    check->checks++;
    return check->allowed;
}

static gboolean
queue_peer_ready (gint fd, GIOCondition condition, gpointer user_data)
{
    QueueTest   *test = user_data;
    const gchar *expected = test->writes ? "AT+VALID\r\n" : "AT+FIRST\r\n";
    const gchar  ok[] = "\r\nOK\r\n";
    gchar        buf[32];
    ssize_t      n;

    g_assert_cmpuint (condition, ==, G_IO_IN);
    g_assert_cmpuint (test->writes, <, 2);
    n = read (fd, buf, sizeof (buf));
    g_assert_cmpint (n, >, 0);
    g_assert_cmpmem (buf, n, expected, strlen (expected));
    if (!test->writes) {
        /* Change eligibility while the first command still owns the port. */
        g_assert_cmpuint (test->cancelled.checks + test->stale.checks + test->valid.checks, ==, 0);
        g_cancellable_cancel (test->cancellable);
        test->stale.allowed = FALSE;
        test->valid.allowed = TRUE;
    }
    test->writes++;
    g_assert_cmpint (write (fd, ok, sizeof (ok) - 1), ==, sizeof (ok) - 1);
    return G_SOURCE_CONTINUE;
}

static void
queued_command_ready (GObject *object, GAsyncResult *res, gpointer user_data)
{
    QueueTest         *test = user_data;
    g_autoptr(GError)  error = NULL;
    g_autofree gchar  *response = NULL;

    response = mm_port_serial_at_command_finish (MM_PORT_SERIAL_AT (object), res, &error);
    switch (test->completions++) {
    case 0:
    case 3:
        g_assert_no_error (error);
        g_assert_cmpstr (response, ==, "");
        break;
    case 1:
        g_assert_error (error, G_IO_ERROR, G_IO_ERROR_CANCELLED);
        g_assert_null (response);
        break;
    case 2:
        g_assert_error (error, MM_CORE_ERROR, MM_CORE_ERROR_ABORTED);
        g_assert_null (response);
        break;
    default:
        g_assert_not_reached ();
    }
}

static void
at_serial_queued_commands (void)
{
    g_autoptr(MMPortSerialAt) port = NULL;
    g_autoptr(GCancellable)   cancellable = g_cancellable_new ();
    g_autoptr(GError)         error = NULL;
    QueueTest                 test = { .cancellable = cancellable };
    gint                      fds[2];
    guint                     watch;

    g_assert_cmpint (socketpair (AF_UNIX, SOCK_SEQPACKET | SOCK_NONBLOCK | SOCK_CLOEXEC, 0, fds), ==, 0);
    port = g_object_new (MM_TYPE_PORT_SERIAL_AT,
                         MM_PORT_DEVICE, "test",
                         MM_PORT_SUBSYS, MM_PORT_SUBSYS_WWAN,
                         MM_PORT_GROUP, MM_PORT_GROUP_USED,
                         MM_PORT_TYPE, MM_PORT_TYPE_AT,
                         MM_PORT_SERIAL_FD, fds[0],
                         NULL);
    mm_port_serial_at_set_response_parser (port, mm_serial_parser_v1_parse,
                                           mm_serial_parser_v1_remove_echo,
                                           mm_serial_parser_v1_new (), mm_serial_parser_v1_destroy);
    g_assert_true (mm_port_serial_open (MM_PORT_SERIAL (port), &error));
    g_assert_no_error (error);
    watch = g_unix_fd_add (fds[1], G_IO_IN, queue_peer_ready, &test);

    test.cancelled.allowed = test.stale.allowed = TRUE;
    mm_port_serial_at_command (port, "+FIRST", 3, FALSE, FALSE, NULL, queued_command_ready, &test);
    mm_port_serial_at_command_full (port, "+CANCEL", 3, FALSE, FALSE, cancellable,
                                    command_allowed, &test.cancelled, queued_command_ready, &test);
    mm_port_serial_at_command_full (port, "+STALE", 3, FALSE, FALSE, NULL,
                                    command_allowed, &test.stale, queued_command_ready, &test);
    mm_port_serial_at_command_full (port, "+VALID", 3, FALSE, FALSE, NULL,
                                    command_allowed, &test.valid, queued_command_ready, &test);
    while (test.completions < 4)
        g_main_context_iteration (NULL, TRUE);
    g_assert_cmpuint (test.writes, ==, 2);
    g_assert_cmpuint (test.cancelled.checks, ==, 0);
    g_assert_cmpuint (test.stale.checks, ==, 1);
    g_assert_cmpuint (test.valid.checks, ==, 1);

    g_source_remove (watch);
    mm_port_serial_close (MM_PORT_SERIAL (port));
    close (fds[1]);
}

int main (int argc, char **argv)
{
    g_test_init (&argc, &argv, NULL);

    g_test_add_func ("/ModemManager/AT-serial/echo-removal", at_serial_echo_removal);
    g_test_add_func ("/ModemManager/AT-serial/parse-ok", at_serial_parse_ok);
    g_test_add_func ("/ModemManager/AT-serial/parse-error", at_serial_parse_error);
    g_test_add_func ("/ModemManager/AT-serial/parse-call-end", at_serial_parse_call_end);
    g_test_add_func ("/ModemManager/AT-serial/queued-commands", at_serial_queued_commands);

    return g_test_run ();
}
