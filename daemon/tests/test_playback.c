/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Exercise the node event handlers without a running desktop or audio
 * server. No production symbols are exported solely for these tests. */
#define PLAYBACK_MIN_MS 5
#include "../src/playback.c"

static void started(void *data)
{
    (*(int *)data)++;
}

static void test_roles(void)
{
    struct spa_dict_item item = SPA_DICT_ITEM_INIT("media.role", "Music");
    struct spa_dict props = SPA_DICT_INIT(&item, 1);
    g_assert_true(eligible(&props));
    item.value = "Event";
    g_assert_false(eligible(&props));
    item.value = "Notification";
    g_assert_false(eligible(&props));
    item.key = "target.object";
    item.value = "alsa_output.example";
    g_assert_false(eligible(&props));
    item.key = "node.virtual";
    item.value = "true";
    g_assert_false(eligible(&props));
    item.key = "stream.monitor";
    g_assert_false(eligible(&props));
}

static void test_state(void)
{
    int events = 0;
    Playback p = { .started = started, .data = &events };
    Stream s = { .owner = &p };
    struct spa_dict props = SPA_DICT_INIT(NULL, 0);
    struct pw_node_info info = { .props = &props, .state = PW_NODE_STATE_IDLE,
                                 .change_mask = PW_NODE_CHANGE_MASK_ALL };
    node_info(&s, &info);
    g_assert_cmpuint(s.pending, ==, 0);
    info.props = NULL;
    info.change_mask = PW_NODE_CHANGE_MASK_STATE;
    info.state = PW_NODE_STATE_RUNNING;
    node_info(&s, &info);
    g_assert_cmpuint(s.pending, !=, 0);
    set_running(&s, false);
    g_assert_cmpuint(s.pending, ==, 0);
    g_assert_cmpint(events, ==, 0);

    node_info(&s, &info);
    node_info(&s, &info);
    g_main_context_iteration(NULL, TRUE);
    g_assert_cmpint(events, ==, 1);
    g_assert_true(playback_active(&p));
    set_running(&s, false);
    g_assert_false(playback_active(&p));
    /* A route change should not undo an explicit disconnect. */
    node_info(&s, &info);
    g_main_context_iteration(NULL, TRUE);
    g_assert_cmpint(events, ==, 1);
    set_running(&s, false);
    s.stopped -= 3 * G_USEC_PER_SEC;
    node_info(&s, &info);
    g_main_context_iteration(NULL, TRUE);
    g_assert_cmpint(events, ==, 2);
    set_running(&s, false);
    g_assert_cmpuint(p.active, ==, 0);
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);
    g_test_add_func("/playback/roles", test_roles);
    g_test_add_func("/playback/state", test_state);
    return g_test_run();
}
