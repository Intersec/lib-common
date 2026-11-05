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

#include <lib-common/unix.h>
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

/* Wrap `xml` in a <root> node, and check that `expr` fails with `err` on the
 * first node of `xml`. */
#define Z_XMLR_CHECK_ERR(xml, expr, err)                                     \
    do {                                                                     \
        Z_HELPER_RUN(z_xmlr_enter_root("<root>" xml "</root>"));             \
        Z_HELPER_RUN(z_xmlr_check_err((expr), (err)));                       \
        xmlr_close(&xmlr_g);                                                 \
    } while (0)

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

    Z_TEST(values, "xmlr: read the values of the nodes") {
        t_scope;
        const char *xml = "<root>"
                          "<str>hello</str>"
                          "<mp>pool</mp>"
                          "<t/>"
                          "<e1/>"
                          "<e2/>"
                          "<cstr>cvalue</cstr>"
                          "<int> 42 </int>"
                          "<hex>1f</hex>"
                          "<i64>-9000000000</i64>"
                          "<u64>18446744073709551615</u64>"
                          "<b1>1</b1>"
                          "<b2> true </b2>"
                          "<b3>FALSE</b3>"
                          "<dbl>1.5</dbl>"
                          "<inner><a>1</a><b/></inner>"
                          "<mpinner><c/></mpinner>"
                          "</root>";
        lstr_t s;
        int i;
        int64_t i64;
        uint64_t u64;
        bool b;
        double d;

        Z_HELPER_RUN(z_xmlr_enter_root(xml));

        Z_ASSERT_N(xmlr_get_strdup(xmlr_g, false, &s));
        Z_ASSERT_LSTREQUAL(s, LSTR("hello"));
        lstr_wipe(&s);
        Z_ASSERT_N(mp_xmlr_get_strdup(t_pool(), xmlr_g, false, &s));
        Z_ASSERT_LSTREQUAL(s, LSTR("pool"));
        Z_ASSERT_N(t_xmlr_get_str(xmlr_g, true, &s));
        Z_ASSERT_LSTREQUAL(s, LSTR_EMPTY_V);
        s = LSTR("x");
        Z_ASSERT_N(xmlr_get_strdup(xmlr_g, true, &s));
        Z_ASSERT_LSTREQUAL(s, LSTR_EMPTY_V);
        s = LSTR("x");
        Z_ASSERT_N(mp_xmlr_get_strdup(t_pool(), xmlr_g, true, &s));
        Z_ASSERT_LSTREQUAL(s, LSTR_EMPTY_V);
        Z_ASSERT_N(xmlr_get_cstr_start(xmlr_g, false, &s));
        Z_ASSERT_LSTREQUAL(s, LSTR("cvalue"));
        Z_ASSERT_N(xmlr_get_cstr_done(xmlr_g));

        Z_ASSERT_N(xmlr_get_int_range(xmlr_g, 0, 100, &i));
        Z_ASSERT_EQ(i, 42);
        Z_ASSERT_N(xmlr_get_int_range_base(xmlr_g, 0, 100, 16, &i));
        Z_ASSERT_EQ(i, 31);
        Z_ASSERT_N(xmlr_get_i64(xmlr_g, &i64));
        Z_ASSERT_EQ(i64, -9000000000);
        Z_ASSERT_N(xmlr_get_u64(xmlr_g, &u64));
        Z_ASSERT_EQ(u64, UINT64_MAX);

        Z_ASSERT_N(xmlr_get_bool(xmlr_g, &b));
        Z_ASSERT(b);
        b = false;
        Z_ASSERT_N(xmlr_get_bool(xmlr_g, &b));
        Z_ASSERT(b);
        Z_ASSERT_N(xmlr_get_bool(xmlr_g, &b));
        Z_ASSERT(!b);
        Z_ASSERT_N(xmlr_get_dbl(xmlr_g, &d));
        Z_ASSERT_EQ(d, 1.5);

        Z_ASSERT_N(xmlr_get_inner_xml(xmlr_g, &s));
        Z_ASSERT_LSTREQUAL(s, LSTR("<a>1</a><b/>"));
        lstr_wipe(&s);
        Z_ASSERT_N(mp_xmlr_get_inner_xml(t_pool(), xmlr_g, &s));
        Z_ASSERT_LSTREQUAL(s, LSTR("<c/>"));

        Z_ASSERT_EQ(xmlr_node_is_closing(xmlr_g), 1);
        Z_ASSERT_N(xmlr_node_close(xmlr_g));
        xmlr_close(&xmlr_g);
    } Z_TEST_END;

    Z_TEST(value_errors) {
        t_scope;
        lstr_t s;
        int i;
        int64_t i64;
        uint64_t u64;
        bool b;
        double d;

        Z_XMLR_CHECK_ERR(
            "<v/>", xmlr_get_strdup(xmlr_g, false, &s),
            "node value is missing"
        );
        Z_XMLR_CHECK_ERR(
            "<v/>", mp_xmlr_get_strdup(t_pool(), xmlr_g, false, &s),
            "node value is missing"
        );
        Z_XMLR_CHECK_ERR(
            "<v></v>", t_xmlr_get_str(xmlr_g, false, &s),
            "node value is missing"
        );
        Z_XMLR_CHECK_ERR(
            "<v><w/></v>", t_xmlr_get_str(xmlr_g, true, &s),
            "expecting closing tag"
        );
        Z_XMLR_CHECK_ERR(
            "<v/>", xmlr_get_cstr_start(xmlr_g, false, &s),
            "node value is missing"
        );

        Z_HELPER_RUN(z_xmlr_enter_root("<root><v><w>x</w></v></root>"));
        Z_ASSERT_N(xmlr_get_cstr_start(xmlr_g, true, &s));
        Z_ASSERT_LSTREQUAL(s, LSTR_EMPTY_V);
        Z_HELPER_RUN(z_xmlr_check_err(
            xmlr_get_cstr_done(xmlr_g), "expecting closing tag"
        ));
        xmlr_close(&xmlr_g);

        Z_XMLR_CHECK_ERR(
            "<v/>", xmlr_get_int_range(xmlr_g, 0, 10, &i),
            "node value is missing"
        );
        Z_XMLR_CHECK_ERR(
            "<v>1x</v>", xmlr_get_int_range(xmlr_g, 0, 10, &i),
            "node value is not an integer"
        );
        Z_XMLR_CHECK_ERR(
            "<v>11</v>", xmlr_get_int_range(xmlr_g, 0, 10, &i),
            "node value isn't in the 0 .. 10 range"
        );
        Z_XMLR_CHECK_ERR(
            "<v/>", xmlr_get_i64(xmlr_g, &i64), "node value is missing"
        );
        Z_XMLR_CHECK_ERR(
            "<v>99999999999999999999</v>", xmlr_get_i64(xmlr_g, &i64),
            "node value is not a valid integer"
        );
        Z_XMLR_CHECK_ERR(
            "<v/>", xmlr_get_u64(xmlr_g, &u64), "node value is missing"
        );
        Z_XMLR_CHECK_ERR(
            "<v>-</v>", xmlr_get_u64(xmlr_g, &u64),
            "node value is not a valid integer"
        );
        Z_XMLR_CHECK_ERR(
            "<v/>", xmlr_get_bool(xmlr_g, &b), "node value is missing"
        );
        Z_XMLR_CHECK_ERR(
            "<v>yes</v>", xmlr_get_bool(xmlr_g, &b),
            "node value is not a valid boolean"
        );
        Z_XMLR_CHECK_ERR(
            "<v>1 2</v>", xmlr_get_bool(xmlr_g, &b),
            "node value is not a valid boolean"
        );
        Z_XMLR_CHECK_ERR(
            "<v/>", xmlr_get_dbl(xmlr_g, &d), "node value is missing"
        );
        Z_XMLR_CHECK_ERR(
            "<v>1.5x</v>", xmlr_get_dbl(xmlr_g, &d),
            "node value is not a valid number"
        );
    } Z_TEST_END;

    Z_TEST(navigation) {
        Z_HELPER_RUN(
            z_xmlr_enter_root("<root><a><x/></a><b/><c>text</c><d/></root>")
        );
        Z_ASSERT_N(xmlr_next_child(xmlr_g));
        Z_ASSERT_EQ(xmlr_node_is_s(xmlr_g, "x"), 1);
        Z_ASSERT_N(xmlr_next_uncle(xmlr_g));
        Z_ASSERT_EQ(xmlr_node_is_s(xmlr_g, "b"), 1);
        Z_ASSERT_EQ(xmlr_next_child(xmlr_g), XMLR_NOCHILD);
        Z_ASSERT_N(xmlr_node_skip_until_s(xmlr_g, "d"));
        Z_ASSERT_EQ(xmlr_node_is_s(xmlr_g, "d"), 1);
        Z_ASSERT_N(xmlr_next_sibling(xmlr_g));
        Z_ASSERT_EQ(xmlr_node_is_closing(xmlr_g), 1);
        Z_HELPER_RUN(z_xmlr_check_err(
            xmlr_node_skip_until_s(xmlr_g, "e"), "missing <e> tag"
        ));
        Z_HELPER_RUN(
            z_xmlr_check_err(xmlr_next_sibling(xmlr_g), "node has no sibling")
        );
        xmlr_close(&xmlr_g);

        Z_HELPER_RUN(
            z_xmlr_enter_root("<root><a/><b></b><c><x/></c></root>")
        );
        Z_ASSERT_ZERO(xmlr_node_enter_s(xmlr_g, "z", XMLR_ENTER_MISSING_OK));
        Z_HELPER_RUN(z_xmlr_check_err(
            xmlr_node_enter_s(xmlr_g, "z", 0), "expecting tag <z>"
        ));
        Z_HELPER_RUN(z_xmlr_check_err(
            xmlr_node_enter_s(xmlr_g, "a", 0), "no child in node <a>"
        ));
        Z_ASSERT_ZERO(xmlr_node_enter_s(xmlr_g, "a", XMLR_ENTER_EMPTY_OK));
        Z_ASSERT_ZERO(xmlr_node_enter_s(xmlr_g, "b", XMLR_ENTER_EMPTY_OK));
        Z_ASSERT_EQ(xmlr_node_enter_s(xmlr_g, "c", 0), 1);
        Z_ASSERT_EQ(xmlr_node_is_s(xmlr_g, "x"), 1);
        xmlr_close(&xmlr_g);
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

    Z_TEST(malformed, "xmlr: report the errors of the parser") {
        const char *xml = "<root><a></root>";
        int saved_stderr;
        int res;

        /* The parser prints its errors on stderr. */
        saved_stderr = dup(STDERR_FILENO);
        devnull_dup(STDERR_FILENO);
        res = xmlr_setup(&xmlr_g, xml, strlen(xml));
        dup2(saved_stderr, STDERR_FILENO);
        p_close(&saved_stderr);

        Z_ASSERT_NEG(res);
        Z_ASSERT_P(xmlr_get_err());
        Z_ASSERT_P(strstr(xmlr_get_err(), "mismatch"), "%s", xmlr_get_err());

        xmlr_clear_err();
        Z_ASSERT_NULL(xmlr_get_err());
        xmlr_close(&xmlr_g);
    } Z_TEST_END;

    Z_TEST(attributes) {
        t_scope;
        const char *xml =
            "<!DOCTYPE root [<!ENTITY ent \"E\">]>"
            "<root s=\"str\" e=\"\" i=\"42\" h=\"ff\" n=\"-5\""
            " u=\"7\" b=\"true\" b2=\"0\" b3=\"False\" d=\"2.5\""
            " ref=\"a&ent;b\" bad=\"x\" bad2=\"1 x\"/>";
        xmlAttrPtr attr;
        lstr_t s;
        int i;
        int64_t i64;
        uint64_t u64;
        bool b;
        double d;

        Z_ASSERT_N(xmlr_setup(&xmlr_g, xml, strlen(xml)));

        Z_ASSERT_NULL(xmlr_find_attr_s(xmlr_g, "missing", false));
        Z_ASSERT_NULL(xmlr_find_attr_s(xmlr_g, "missing", true));
        Z_ASSERT_P(xmlr_get_err());
        Z_ASSERT_P(
            strstr(xmlr_get_err(), "missing [missing] attribute"), "%s",
            xmlr_get_err()
        );

        Z_ASSERT_P(attr = xmlr_find_attr_s(xmlr_g, "s", true));
        Z_ASSERT_N(t_xmlr_getattr_str(xmlr_g, attr, false, &s));
        Z_ASSERT_LSTREQUAL(s, LSTR("str"));

        Z_ASSERT_P(attr = xmlr_find_attr_s(xmlr_g, "e", true));
        Z_ASSERT_N(t_xmlr_getattr_str(xmlr_g, attr, true, &s));
        Z_ASSERT_LSTREQUAL(s, LSTR_EMPTY_V);
        s = LSTR("x");
        Z_ASSERT_N(t_xmlr_getattr_str(xmlr_g, attr, false, &s));
        Z_ASSERT_LSTREQUAL(s, LSTR_EMPTY_V);

        Z_ASSERT_P(attr = xmlr_find_attr_s(xmlr_g, "i", true));
        Z_ASSERT_N(xmlr_getattr_int_range(xmlr_g, attr, 0, 100, &i));
        Z_ASSERT_EQ(i, 42);
        Z_HELPER_RUN(z_xmlr_check_err(
            xmlr_getattr_int_range(xmlr_g, attr, 0, 10, &i),
            "[i] value isn't in the 0 .. 10 range"
        ));
        Z_ASSERT_P(attr = xmlr_find_attr_s(xmlr_g, "h", true));
        Z_ASSERT_N(xmlr_getattr_int_range_base(xmlr_g, attr, 0, 300, 16, &i));
        Z_ASSERT_EQ(i, 255);
        Z_ASSERT_P(attr = xmlr_find_attr_s(xmlr_g, "n", true));
        Z_ASSERT_N(xmlr_getattr_i64(xmlr_g, attr, &i64));
        Z_ASSERT_EQ(i64, -5);
        Z_ASSERT_P(attr = xmlr_find_attr_s(xmlr_g, "u", true));
        Z_ASSERT_N(xmlr_getattr_u64(xmlr_g, attr, &u64));
        Z_ASSERT_EQ(u64, 7U);
        Z_ASSERT_P(attr = xmlr_find_attr_s(xmlr_g, "b", true));
        Z_ASSERT_N(xmlr_getattr_bool(xmlr_g, attr, &b));
        Z_ASSERT(b);
        Z_ASSERT_P(attr = xmlr_find_attr_s(xmlr_g, "b2", true));
        Z_ASSERT_N(xmlr_getattr_bool(xmlr_g, attr, &b));
        Z_ASSERT(!b);
        Z_ASSERT_P(attr = xmlr_find_attr_s(xmlr_g, "b3", true));
        b = true;
        Z_ASSERT_N(xmlr_getattr_bool(xmlr_g, attr, &b));
        Z_ASSERT(!b);
        Z_ASSERT_P(attr = xmlr_find_attr_s(xmlr_g, "d", true));
        Z_ASSERT_N(xmlr_getattr_dbl(xmlr_g, attr, &d));
        Z_ASSERT_EQ(d, 2.5);

        /* The value holds an entity reference. */
        Z_ASSERT_P(attr = xmlr_find_attr_s(xmlr_g, "ref", true));
        Z_ASSERT_N(t_xmlr_getattr_str(xmlr_g, attr, false, &s));
        Z_ASSERT_LSTREQUAL(s, LSTR("aEb"));

        Z_ASSERT_P(attr = xmlr_find_attr_s(xmlr_g, "bad", true));
        Z_HELPER_RUN(z_xmlr_check_err(
            xmlr_getattr_int_range(xmlr_g, attr, 0, 10, &i),
            "[bad] value is not an integer"
        ));
        Z_HELPER_RUN(z_xmlr_check_err(
            xmlr_getattr_i64(xmlr_g, attr, &i64),
            "[bad] value is not a valid integer"
        ));
        Z_HELPER_RUN(z_xmlr_check_err(
            xmlr_getattr_u64(xmlr_g, attr, &u64),
            "[bad] value is not a valid integer"
        ));
        Z_HELPER_RUN(z_xmlr_check_err(
            xmlr_getattr_bool(xmlr_g, attr, &b),
            "[bad] value is not a valid boolean"
        ));
        Z_HELPER_RUN(z_xmlr_check_err(
            xmlr_getattr_dbl(xmlr_g, attr, &d),
            "[bad] value is not a valid number"
        ));
        Z_ASSERT_P(attr = xmlr_find_attr_s(xmlr_g, "bad2", true));
        Z_HELPER_RUN(z_xmlr_check_err(
            xmlr_getattr_bool(xmlr_g, attr, &b),
            "[bad2] value is not a valid boolean"
        ));

        xmlr_close(&xmlr_g);
    } Z_TEST_END;
} Z_GROUP_END;

/* LCOV_EXCL_STOP */
