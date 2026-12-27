/* GStreamer
 *
 * Unit tests for adaptive demux2 manifest download error handling
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Library General Public
 * License as published by the Free Software Foundation; either
 * version 2 of the License, or (at your option) any later version.
 */

#ifdef HAVE_CONFIG_H
#include "config.h"
#endif

#include <libsoup/soup.h>
#include <gst/check/gstcheck.h>

#include "gstadaptivedemux-private.h"

#if !SOUP_CHECK_VERSION(3, 0, 0)
#define SoupServerMessage SoupMessage
#define soup_server_message_get_response_headers(x) ((x)->response_headers)
#define soup_server_message_get_response_body(x) ((x)->response_body)
#define soup_server_message_set_status(x, s, r) soup_message_set_status(x, s)
#define gst_soup_uri_free soup_uri_free
#define gst_soup_uri_get_port(x) soup_uri_get_port(x)
#else
#define gst_soup_uri_free g_uri_unref
#define gst_soup_uri_get_port(x) g_uri_get_port(x)
#endif

typedef struct
{
  gint update_count;
  GstFlowReturn parse_result;
} TestState;

typedef struct
{
  GstFlowReturn (*update_manifest_data) (GstAdaptiveDemux *, GstBuffer *);
  GstClockTime (*get_duration) (GstAdaptiveDemux *);
  gboolean (*is_live) (GstAdaptiveDemux *);
  gboolean (*requires_periodical_playlist_update) (GstAdaptiveDemux *);
  gint64 (*get_manifest_update_interval) (GstAdaptiveDemux *);
} TestClassState;

static GstFlowReturn
test_update_manifest_data (GstAdaptiveDemux * demux, GstBuffer * buffer)
{
  TestState *state = g_object_get_data (G_OBJECT (demux),
      "manifest-test-state");

  g_atomic_int_inc (&state->update_count);
  return state->parse_result;
}

static GstClockTime
test_get_duration (GstAdaptiveDemux * demux)
{
  return GST_CLOCK_TIME_NONE;
}

static gboolean
test_is_live (GstAdaptiveDemux * demux)
{
  return FALSE;
}

static gboolean
test_requires_periodical_update (GstAdaptiveDemux * demux)
{
  return FALSE;
}

static gint64
test_get_update_interval (GstAdaptiveDemux * demux)
{
  return 1000;
}

static void
test_class_save_and_override (GstAdaptiveDemuxClass * klass,
    TestClassState * saved)
{
  saved->update_manifest_data = klass->update_manifest_data;
  saved->get_duration = klass->get_duration;
  saved->is_live = klass->is_live;
  saved->requires_periodical_playlist_update =
      klass->requires_periodical_playlist_update;
  saved->get_manifest_update_interval = klass->get_manifest_update_interval;

  klass->update_manifest_data = test_update_manifest_data;
  klass->get_duration = test_get_duration;
  klass->is_live = test_is_live;
  klass->requires_periodical_playlist_update = test_requires_periodical_update;
  klass->get_manifest_update_interval = test_get_update_interval;
}

static void
test_class_restore (GstAdaptiveDemuxClass * klass, TestClassState * saved)
{
  klass->update_manifest_data = saved->update_manifest_data;
  klass->get_duration = saved->get_duration;
  klass->is_live = saved->is_live;
  klass->requires_periodical_playlist_update =
      saved->requires_periodical_playlist_update;
  klass->get_manifest_update_interval = saved->get_manifest_update_interval;
}

typedef enum
{
  TEST_EXPECT_NO_ERROR,
  TEST_EXPECT_DOWNLOAD_ERROR,
  TEST_EXPECT_PARSE_ERROR
} TestErrorExpectation;

typedef enum
{
  TEST_SERVER_EMPTY_ONCE,
  TEST_SERVER_ALWAYS_EMPTY,
  TEST_SERVER_HTTP_ERROR,
  TEST_SERVER_HTTP_ERROR_ONCE,
  TEST_SERVER_VALID
} TestServerMode;

typedef struct
{
  GMainContext *context;
  GMainLoop *loop;
  GThread *thread;
  SoupServer *server;
  gchar *uri;
  guint port;
  gint requests;
  TestServerMode mode;
} TestServer;

static void
test_server_callback (SoupServer * server, SoupServerMessage * msg,
    const char *path, GHashTable * query,
#if !SOUP_CHECK_VERSION(3, 0, 0)
    SoupClientContext * context,
#endif
    gpointer data)
{
  TestServer *test = data;
  gint request = g_atomic_int_add (&test->requests, 1);

  if (test->mode == TEST_SERVER_HTTP_ERROR ||
      (test->mode == TEST_SERVER_HTTP_ERROR_ONCE && request == 0)) {
    soup_message_headers_append (soup_server_message_get_response_headers (msg),
        "Content-Length", "0");
    soup_server_message_set_status (msg, SOUP_STATUS_INTERNAL_SERVER_ERROR,
        NULL);
    return;
  }

  soup_server_message_set_status (msg, SOUP_STATUS_OK, NULL);
  if (test->mode == TEST_SERVER_VALID ||
      (test->mode == TEST_SERVER_EMPTY_ONCE && request > 0) ||
      (test->mode == TEST_SERVER_HTTP_ERROR_ONCE && request > 0)) {
    soup_message_body_append (soup_server_message_get_response_body (msg),
        SOUP_MEMORY_COPY, "manifest", 8);
  } else {
    soup_message_headers_append (soup_server_message_get_response_headers (msg),
        "Content-Length", "0");
  }
}

static gpointer
test_server_thread (gpointer data)
{
  TestServer *test = data;

  g_main_context_push_thread_default (test->context);
  g_main_loop_run (test->loop);
  g_main_context_pop_thread_default (test->context);
  return NULL;
}

static void
test_server_start (TestServer * test, TestServerMode mode)
{
  GSocketAddress *address;
  GError *error = NULL;
  GSList *uris;

  memset (test, 0, sizeof (*test));
  test->mode = mode;
  test->context = g_main_context_new ();

  g_main_context_push_thread_default (test->context);
  test->server = soup_server_new (NULL, NULL);
  soup_server_add_handler (test->server, NULL, test_server_callback, test,
      NULL);
  address = g_inet_socket_address_new_from_string ("127.0.0.1", 0);
  soup_server_listen (test->server, address, 0, &error);
  g_object_unref (address);
  g_main_context_pop_thread_default (test->context);

  fail_unless (error == NULL, "%s",
      GST_STR_NULL (error ? error->message : NULL));
  uris = soup_server_get_uris (test->server);
  fail_unless_equals_int (g_slist_length (uris), 1);
  test->port = gst_soup_uri_get_port (uris->data);
  g_slist_free_full (uris, (GDestroyNotify) gst_soup_uri_free);
  test->uri = g_strdup_printf ("http://127.0.0.1:%u/manifest", test->port);

  test->loop = g_main_loop_new (test->context, FALSE);
  test->thread = g_thread_new ("adaptive-demux-test-server",
      test_server_thread, test);
}

static void
test_server_stop (TestServer * test)
{
  g_main_loop_quit (test->loop);
  g_thread_join (test->thread);
  g_object_unref (test->server);
  g_main_loop_unref (test->loop);
  g_main_context_unref (test->context);
  g_free (test->uri);
}

static GstMessage *
test_pop_error (GstBus * bus, guint timeout_ms)
{
  GstMessage *msg = NULL;
  guint i;

  for (i = 0; i < timeout_ms / 10; i++) {
    g_main_context_iteration (NULL, FALSE);
    msg = gst_bus_timed_pop_filtered (bus, 10 * GST_MSECOND, GST_MESSAGE_ERROR);
    if (msg)
      break;
  }
  return msg;
}

static void
test_drain_default_context (void)
{
  while (g_main_context_pending (NULL))
    g_main_context_iteration (NULL, FALSE);
}

static void
run_manifest_test (TestServerMode mode, gint max_retries,
    guint expected_requests, TestErrorExpectation expectation)
{
  TestServer server;
  TestState state = { 0 };
  TestClassState saved_class;
  GstAdaptiveDemux *demux;
  GstAdaptiveDemuxClass *klass;
  GstElement *pipeline;
  GstElement *element;
  GstBus *bus;
  GstMessage *msg;
  GstFlowReturn flow;
  GError *error = NULL;
  gchar *debug = NULL;
  guint i;

  state.parse_result = expectation == TEST_EXPECT_PARSE_ERROR ?
      GST_FLOW_ERROR : GST_FLOW_OK;
  test_server_start (&server, mode);
  pipeline = gst_pipeline_new (NULL);
  element = gst_element_factory_make ("dashdemux2", NULL);
  fail_unless (element != NULL, "dashdemux2 is not available");
  demux = GST_ADAPTIVE_DEMUX_CAST (element);
  klass = (GstAdaptiveDemuxClass *) G_OBJECT_GET_CLASS (element);
  gst_bin_add (GST_BIN (pipeline), element);
  GST_OBJECT_FLAG_SET (pipeline, GST_BIN_FLAG_STREAMS_AWARE);
  bus = gst_element_get_bus (pipeline);
  g_object_set_data (G_OBJECT (element), "manifest-test-state", &state);
  test_class_save_and_override (klass, &saved_class);

  g_object_set (element, "max-retries", max_retries,
      "retry-backoff-factor", 0.0, NULL);

  fail_unless (gst_element_set_state (element,
          GST_STATE_PAUSED) != GST_STATE_CHANGE_FAILURE);
  demux->manifest_uri = g_strdup (server.uri);
  if (expectation == TEST_EXPECT_PARSE_ERROR) {
    g_free (demux->manifest_base_uri);
    demux->manifest_base_uri = g_strdup ("old-base");
  }
  demux->priv->manifest_updates_enabled = TRUE;

  GST_MANIFEST_LOCK (demux);
  flow = klass->update_manifest (demux);
  GST_MANIFEST_UNLOCK (demux);
  fail_unless_equals_int (flow, GST_FLOW_OK);

  if (expectation != TEST_EXPECT_NO_ERROR) {
    msg = test_pop_error (bus, 5000);
    fail_unless (msg != NULL, "Timed out waiting for manifest error");
    gst_message_parse_error (msg, &error, &debug);
    if (expectation == TEST_EXPECT_DOWNLOAD_ERROR) {
      fail_unless_equals_int (error->domain, GST_RESOURCE_ERROR);
      fail_unless_equals_int (error->code, GST_RESOURCE_ERROR_FAILED);
      fail_unless (debug != NULL && strstr (debug, "HTTP status") != NULL,
          "Unexpected error debug info: %s", GST_STR_NULL (debug));
      fail_unless_equals_int (g_atomic_int_get (&state.update_count), 0);
    } else {
      fail_unless_equals_int (error->domain, GST_STREAM_ERROR);
      fail_unless_equals_int (error->code, GST_STREAM_ERROR_FAILED);
      fail_unless (debug != NULL
          && strstr (debug, "Could not update playlist") != NULL,
          "Unexpected error debug info: %s", GST_STR_NULL (debug));
      fail_unless_equals_int (g_atomic_int_get (&state.update_count), 1);
      fail_unless_equals_string ("old-base", demux->manifest_base_uri);
    }
    g_clear_error (&error);
    g_free (debug);
    gst_message_unref (msg);
  } else {
    for (i = 0; i < 500; i++) {
      if (g_atomic_int_get (&state.update_count) > 0)
        break;
      g_main_context_iteration (NULL, FALSE);
      g_usleep (10000);
    }
    fail_unless_equals_int (g_atomic_int_get (&state.update_count), 1);
  }

  fail_unless_equals_int (g_atomic_int_get (&server.requests),
      (gint) expected_requests);
  msg = test_pop_error (bus, 100);
  fail_unless (msg == NULL, "Unexpected additional manifest error");

  gst_element_set_state (element, GST_STATE_NULL);
  test_drain_default_context ();
  test_class_restore (klass, &saved_class);
  g_object_set_data (G_OBJECT (element), "manifest-test-state", NULL);
  gst_object_unref (bus);
  gst_object_unref (pipeline);
  test_server_stop (&server);
}

GST_START_TEST (test_manifest_empty_retry)
{
  run_manifest_test (TEST_SERVER_EMPTY_ONCE, -1, 2, TEST_EXPECT_NO_ERROR);
}

GST_END_TEST;

GST_START_TEST (test_manifest_empty_retry_exhausted)
{
  run_manifest_test (TEST_SERVER_ALWAYS_EMPTY, 1, 2,
      TEST_EXPECT_DOWNLOAD_ERROR);
}

GST_END_TEST;

GST_START_TEST (test_manifest_http_error)
{
  run_manifest_test (TEST_SERVER_HTTP_ERROR, 0, 1, TEST_EXPECT_DOWNLOAD_ERROR);
}

GST_END_TEST;

GST_START_TEST (test_manifest_http_error_retry)
{
  run_manifest_test (TEST_SERVER_HTTP_ERROR_ONCE, 1, 2, TEST_EXPECT_NO_ERROR);
}

GST_END_TEST;

GST_START_TEST (test_manifest_http_error_retry_exhausted)
{
  run_manifest_test (TEST_SERVER_HTTP_ERROR, 1, 2, TEST_EXPECT_DOWNLOAD_ERROR);
}

GST_END_TEST;

GST_START_TEST (test_manifest_parse_error)
{
  run_manifest_test (TEST_SERVER_VALID, 0, 1, TEST_EXPECT_PARSE_ERROR);
}

GST_END_TEST;

static Suite *
adaptivedemux2_suite (void)
{
  Suite *s = suite_create ("adaptivedemux2");
  TCase *tc = tcase_create ("manifest_download");

  suite_add_tcase (s, tc);
  tcase_add_test (tc, test_manifest_empty_retry);
  tcase_add_test (tc, test_manifest_empty_retry_exhausted);
  tcase_add_test (tc, test_manifest_http_error);
  tcase_add_test (tc, test_manifest_http_error_retry);
  tcase_add_test (tc, test_manifest_http_error_retry_exhausted);
  tcase_add_test (tc, test_manifest_parse_error);
  return s;
}

GST_CHECK_MAIN (adaptivedemux2);
