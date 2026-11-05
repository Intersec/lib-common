/***************************************************************************/
/*                                                                         */
/* Copyright 2026 INTERSEC SA                                              */
/*                                                                         */
/* Licensed under the Apache License, Version 2.0 (the "License");         */
/* you may not use this file except in compliance with the License.        */
/* You may obtain a copy of the License at                                 */
/*                                                                         */
/*     http://www.apache.org/licenses/LICENSE-2.0                          */
/*                                                                         */
/* Unless required by applicable law or agreed to in writing, software     */
/* distributed under the License is distributed on an "AS IS" BASIS,       */
/* WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.*/
/* See the License for the specific language governing permissions and     */
/* limitations under the License.                                          */
/*                                                                         */
/***************************************************************************/

/* LCOV_EXCL_START */

#include <lib-common/xmlr.h>
#include <lib-common/z.h>

/* Set up the reader on `xml`, and enter its root node. */
static int z_xmlr_enter_root(const char *xml)
{
    Z_ASSERT_N(xmlr_setup(&xmlr_g, xml, strlen(xml)));
    Z_ASSERT_EQ(xmlr_node_enter_s(xmlr_g, "root", 0), 1);

    Z_HELPER_END;
}

static int z_xmlr_check_err(int res, const char *err)
{
    Z_ASSERT_EQ(res, XMLR_ERROR);
    Z_ASSERT_P(xmlr_get_err());
    Z_ASSERT_P(strstr(xmlr_get_err(), err), "%s", xmlr_get_err());

    Z_HELPER_END;
}

Z_GROUP_EXPORT(xmlr) {
    Z_TEST(xmlr_node_get_xmlns) {
        lstr_t body = LSTR("<ns:elt xmlns:ns=\"ns_uri\" />");
        lstr_t name;
        lstr_t ns;

        Z_ASSERT(xmlr_setup(&xmlr_g, body.s, body.len) >= 0);

        Z_ASSERT(xmlr_node_get_local_name(xmlr_g, &name) >= 0);
        Z_ASSERT_STREQUAL(name.s, "elt");

        ns = xmlr_node_get_xmlns(xmlr_g);
        Z_ASSERT_STREQUAL(ns.s, "ns");

        xmlr_close(&xmlr_g);
    } Z_TEST_END;

    Z_TEST(xmlr_node_get_xmlns_uri) {
        lstr_t body = LSTR("<ns:elt xmlns:ns=\"ns_uri\" />");
        lstr_t name;
        lstr_t ns_uri;

        Z_ASSERT(xmlr_setup(&xmlr_g, body.s, body.len) >= 0);

        Z_ASSERT(xmlr_node_get_local_name(xmlr_g, &name) >= 0);
        Z_ASSERT_STREQUAL(name.s, "elt");

        ns_uri = xmlr_node_get_xmlns_uri(xmlr_g);
        Z_ASSERT_STREQUAL(ns_uri.s, "ns_uri");

        xmlr_close(&xmlr_g);
    } Z_TEST_END;

    Z_TEST(xmlr_node_get_xmlns_no_uri) {
        lstr_t body = LSTR("<elt xmlns:ns=\"ns_uri\" />");
        lstr_t name;
        lstr_t ns_uri;

        Z_ASSERT(xmlr_setup(&xmlr_g, body.s, body.len) >= 0);

        Z_ASSERT(xmlr_node_get_local_name(xmlr_g, &name) >= 0);
        Z_ASSERT_STREQUAL(name.s, "elt");

        ns_uri = xmlr_node_get_xmlns_uri(xmlr_g);
        Z_ASSERT(ns_uri.len == 0);

        xmlr_close(&xmlr_g);
    } Z_TEST_END;

    Z_TEST(node_should_close) {
        t_scope;
        lstr_t xml = LSTR(
            "<root>                                       "
            "    <child1>                                 "
            "       <granchild>value_granchild</granchild>"
            "    </child1>                                "
            "    <child2>value_child2</child2>            "
            "    <child3 attr=\"autoclosing\" />          "
            "    <child4><!--empty-->  </child4>          "
            " </root>"
        );
        lstr_t val = LSTR_NULL;

        xmlr_setup(&xmlr_g, xml.s, xml.len);
        Z_ASSERT_EQ(xmlr_node_open_s(xmlr_g, "root"), 1);
        Z_ASSERT_EQ(xmlr_node_open_s(xmlr_g, "child1"), 1);
        Z_ASSERT_ZERO(t_xmlr_get_str(xmlr_g, false, &val));
        Z_ASSERT_LSTREQUAL(val, LSTR("value_granchild"));
        Z_ASSERT_ZERO(xmlr_node_close(xmlr_g)); /* </child1> */
        Z_ASSERT_EQ(xmlr_node_is_s(xmlr_g, "child2"), 1);
        Z_ASSERT_ZERO(xmlr_node_is_closing(xmlr_g)); /* not empty */
        Z_ASSERT_ZERO(t_xmlr_get_str(xmlr_g, false, &val));
        Z_ASSERT_LSTREQUAL(val, LSTR("value_child2"));
        Z_ASSERT_EQ(xmlr_node_is_s(xmlr_g, "child3"), 1);
        /* </child3> autoclosing, should close */
        Z_ASSERT_ZERO(xmlr_node_close(xmlr_g));
        Z_ASSERT_EQ(xmlr_node_is_s(xmlr_g, "child4"), 1);
        /* </child4> empty, should close */
        Z_ASSERT_ZERO(xmlr_node_close(xmlr_g));
        Z_ASSERT_ZERO(xmlr_node_close(xmlr_g)); /* </root> should close */
    } Z_TEST_END;

    Z_TEST(node_should_not_close) {
        lstr_t xml = LSTR("<root><child>value_child</child></root>");

        xmlr_setup(&xmlr_g, xml.s, xml.len);
        Z_ASSERT_EQ(xmlr_node_open_s(xmlr_g, "root"), 1);
        Z_ASSERT_EQ(xmlr_node_is_s(xmlr_g, "child"), 1);
        Z_ASSERT_NEG(xmlr_node_close(xmlr_g));
    } Z_TEST_END;

    Z_TEST(node_should_close_2) {
        lstr_t xml = LSTR("<root><child>value_child</child></root>");

        xmlr_setup(&xmlr_g, xml.s, xml.len);
        Z_ASSERT_EQ(xmlr_node_open_s(xmlr_g, "root"), 1);
        Z_ASSERT_EQ(xmlr_node_is_s(xmlr_g, "child"), 1);
        Z_ASSERT_ZERO(xmlr_node_skip_s(xmlr_g, "child", XMLR_ENTER_EMPTY_OK));
        Z_ASSERT_ZERO(xmlr_node_close(xmlr_g));
    } Z_TEST_END;

    Z_TEST(error_location, "xmlr: the error gives the path of the node") {
        SB_1k(xml);

        for (int i = 0; i < 40; i++) {
            sb_adds(&xml, "<root>");
        }
        sb_adds(&xml, "<leaf/>");
        for (int i = 0; i < 40; i++) {
            sb_adds(&xml, "</root>");
        }

        Z_ASSERT_N(xmlr_setup(&xmlr_g, xml.data, xml.len));
        for (int i = 0; i < 40; i++) {
            Z_ASSERT_EQ(xmlr_node_enter_s(xmlr_g, "root", 0), 1);
        }
        Z_HELPER_RUN(z_xmlr_check_err(
            xmlr_node_enter_s(xmlr_g, "other", 0),
            "1: near .../root/root/root/"
        ));
        Z_ASSERT(lstr_endswith(
            LSTR(xmlr_get_err()), LSTR("/root/leaf: expecting tag <other>")
        ));
        xmlr_close(&xmlr_g);

        /* At depth 31, the path holds the whole document. */
        sb_reset(&xml);
        for (int i = 0; i < 30; i++) {
            sb_adds(&xml, "<root>");
        }
        sb_adds(&xml, "<leaf/>");
        for (int i = 0; i < 30; i++) {
            sb_adds(&xml, "</root>");
        }
        Z_ASSERT_N(xmlr_setup(&xmlr_g, xml.data, xml.len));
        for (int i = 0; i < 30; i++) {
            Z_ASSERT_EQ(xmlr_node_enter_s(xmlr_g, "root", 0), 1);
        }
        Z_HELPER_RUN(z_xmlr_check_err(
            xmlr_node_enter_s(xmlr_g, "other", 0), "1: near /root/root/"
        ));
        xmlr_close(&xmlr_g);

        Z_HELPER_RUN(z_xmlr_enter_root("<root><a>text</a></root>"));
        Z_HELPER_RUN(z_xmlr_check_err(
            xmlr_get_bool(xmlr_g, &(bool){false}), "1: near /root/a/text(): "
        ));
        xmlr_close(&xmlr_g);
    } Z_TEST_END;
} Z_GROUP_END;

/* LCOV_EXCL_STOP */
