#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// Emscripten header for exporting functions
#include <emscripten.h>

// Libxml2 and Libxslt headers
#include <libexslt/exslt.h>
#include <libxml/parser.h>
#include <libxml/parserInternals.h>
#include <libxml/tree.h>
#include <libxml/xmlstring.h>
#include <libxml/xpath.h>
#include <libxml/xpathInternals.h>
#include <libxslt/documents.h>
#include <libxslt/imports.h>
#include <libxslt/security.h>
#include <libxslt/templates.h>
#include <libxslt/transform.h>
#include <libxslt/xslt.h>
#include <libxslt/xsltInternals.h>
#include <libxslt/variables.h>
#include <libxslt/xsltutils.h>

// Forward declaration for our JS fetch function.
const char *fetch_and_load_document(const char *url, int is_stylesheet);

// Logs a message to the console at the given xmlErrorLevel, prefixed with
// "file:line: " if a file is given.
EM_JS(void, log_to_console, (int level, const char *message, const char *file, int line), {
  var text = UTF8ToString(message).trimEnd();
  if (file) {
    text = UTF8ToString(file) + ':' + line + ': ' + text;
  }
  if (level === 0 /* XML_ERR_NONE */) {
    console.debug(text);
  } else if (level === 1 /* XML_ERR_WARNING */) {
    console.warn(text);
  } else {
    console.error(text);
  }
});

// Like Chrome, log libxml2's structured errors (e.g. parse errors) to the
// console at their own level.
static void log_structured_error(void *ctx, const xmlError *error) {
  if (error && error->message) {
    log_to_console(error->level, error->message, error->file, error->line);
  }
}

// libxslt reports warnings (e.g. for version="2.0" stylesheets), errors, and
// xsl:message output through the generic error handlers. Native XSLT doesn't
// log these, so buffer them, and only log them if the transformation fails.
static char *generic_errors = NULL;
static size_t generic_errors_len = 0;

static void buffer_generic_error(void *ctx, const char *msg, ...) {
  va_list args;
  va_start(args, msg);
  int len = vsnprintf(NULL, 0, msg, args);
  va_end(args);
  if (len <= 0) {
    return;
  }
  char *grown = realloc(generic_errors, generic_errors_len + len + 1);
  if (!grown) {
    return;
  }
  generic_errors = grown;
  va_start(args, msg);
  vsnprintf(generic_errors + generic_errors_len, len + 1, msg, args);
  va_end(args);
  generic_errors_len += len;
}

// Use EM_JS to define a JavaScript function that can be called from C.
// This function will use the fetch API to get a document from a URL.
// It uses Asyncify to pause the C code and wait for the async JS to complete.
// For stylesheet loads (xsl:import/xsl:include), a stylesheet that was already
// fetched and preprocessed by compileImports (in xslt-polyfill-src.js) is used
// instead of fetching it again.
EM_JS(const char *, fetch_and_load_document, (const char *url, int is_stylesheet), {
  return Asyncify.handleSleep(function(wakeUp) {
    var urlStr = UTF8ToString(url);
    var preprocessed = null;
    Promise.resolve()
        .then(function() {
          var resolved = new URL(urlStr, window.location.href);
          if (resolved.protocol === 'data:') {
            throw new Error('data: URLs are not allowed');
          }
          if (window.location.origin === 'null') {
            if (window.location.protocol !== 'file:' ||
                resolved.protocol !== 'file:') {
              throw new Error('Cross-origin URLs are not allowed');
            }
          } else if (resolved.origin !== window.location.origin) {
            throw new Error('Cross-origin URLs are not allowed');
          }
          var stylesheets = Module['preprocessedStylesheets'];
          if (is_stylesheet && stylesheets && stylesheets.has(resolved.href)) {
            preprocessed = stylesheets.get(resolved.href);
            return null;
          }
          return fetch(resolved.href, {mode : 'same-origin'});
        })
        .then(function(response) {
          if (preprocessed !== null) {
            return preprocessed;
          }
          if (!response.ok) {
            return null;
          }
          if (response.url) {
            var finalUrl = new URL(response.url, window.location.href);
            if (finalUrl.protocol === 'data:' ||
                (window.location.origin !== 'null' &&
                 finalUrl.origin !== window.location.origin)) {
              return null;
            }
          }
          // Decode the document in its own encoding (see decodeXmlBytes in
          // xslt-polyfill-src.js). Response.text() always decodes as UTF-8.
          if (Module['decodeXmlBytes']) {
            return response.arrayBuffer().then(function(buffer) {
              return Module['decodeXmlBytes'](new Uint8Array(buffer),
                                              response.headers.get('Content-Type'));
            });
          }
          return response.text();
        })
        .then(function(text) {
          if (text === null) {
            wakeUp(0);
            return;
          }
          // Allocate memory in the WASM heap for the fetched text
          // and wake up the C code with a pointer to it.
          var buffer = stringToNewUTF8(text);
          wakeUp(buffer);
        })
        .catch(function(err) {
          console.error(
              "XSLT Polyfill: Failed to fetch an external document included " +
              "via <xsl:import>, <xsl:include>, or document().\n" +
              "URL: " + urlStr + "\n" +
              "External documents must be same-origin and may not use data: URLs.");
          wakeUp(0);
        });
  });
});

EM_JS(void, clear_collate_cache, (), {
  Module.stringCache = new Map();
});

EM_JS(int, js_collate,
      (const char *s1, const char *s2, const char *lang, int lowerFirst), {
        try {
          if (!Module.stringCache) {
            Module.stringCache = new Map();
          }
          let str1 = Module.stringCache.get(s1);
          if (str1 === undefined) {
            str1 = UTF8ToString(s1);
            Module.stringCache.set(s1, str1);
          }
          let str2 = Module.stringCache.get(s2);
          if (str2 === undefined) {
            str2 = UTF8ToString(s2);
            Module.stringCache.set(s2, str2);
          }
          const l = (lang && lang !== "") ? UTF8ToString(lang) : undefined;

          const options = {usage : 'sort', sensitivity : 'variant'};
          if (lowerFirst === 1)
            options.caseFirst = 'lower';
          else if (lowerFirst === 0)
            options.caseFirst = 'upper';

          return str1.localeCompare(str2, l, options);
        } catch (e) {
          console.error('js_collate error:', e);
          return 0;
        }
      });

static int xslt_polyfill_compare_objects(xmlXPathObjectPtr res1,
                                         xmlXPathObjectPtr res2, int number,
                                         int desc, const char *lang,
                                         int lower_first) {
  int tst = 0;
  if (res1 == NULL) {
    if (res2 != NULL)
      tst = 1;
  } else if (res2 == NULL) {
    tst = -1;
  } else {
    if (number) {
      if (xmlXPathIsNaN(res1->floatval)) {
        if (xmlXPathIsNaN(res2->floatval))
          tst = 0;
        else
          tst = -1;
      } else if (xmlXPathIsNaN(res2->floatval))
        tst = 1;
      else if (res1->floatval == res2->floatval)
        tst = 0;
      else if (res1->floatval > res2->floatval)
        tst = 1;
      else
        tst = -1;
    } else {
      tst = js_collate((const char *)res1->stringval,
                       (const char *)res2->stringval, lang, lower_first);
    }
    if (desc)
      tst = -tst;
  }
  return tst;
}

static xmlXPathObjectPtr *
xslt_polyfill_compute_sort_result(xsltTransformContextPtr ctxt, xmlNodePtr sort,
                                  int number) {
  const xsltStylePreComp *comp;
  xmlXPathObjectPtr *results = NULL;
  xmlNodeSetPtr list = NULL;
  xmlXPathObjectPtr res;
  int len = 0;
  int i;
  xmlNodePtr oldNode;
  xmlNodePtr oldInst;
  int oldPos, oldSize;
  int oldNsNr;
  xmlNsPtr *oldNamespaces;

  comp = (const xsltStylePreComp *)sort->psvi;
  if (comp == NULL) {
    return (NULL);
  }

  if ((comp->select == NULL) || (comp->comp == NULL))
    return (NULL);

  list = ctxt->nodeList;
  if ((list == NULL) || (list->nodeNr <= 1))
    return (NULL);

  len = list->nodeNr;

  results = (xmlXPathObjectPtr *)xmlMalloc(len * sizeof(xmlXPathObjectPtr));
  if (results == NULL) {
    return (NULL);
  }

  oldInst = ctxt->inst;
  oldNode = ctxt->xpathCtxt->node;
  oldPos = ctxt->xpathCtxt->proximityPosition;
  oldSize = ctxt->xpathCtxt->contextSize;
  oldNsNr = ctxt->xpathCtxt->nsNr;
  oldNamespaces = ctxt->xpathCtxt->namespaces;

  for (i = 0; i < len; i++) {
    ctxt->inst = sort;
    ctxt->xpathCtxt->contextSize = len;
    ctxt->xpathCtxt->proximityPosition = i + 1;
    ctxt->node = list->nodeTab[i];
    ctxt->xpathCtxt->node = ctxt->node;

    ctxt->xpathCtxt->namespaces = comp->nsList;
    ctxt->xpathCtxt->nsNr = comp->nsNr;

    res = xmlXPathCompiledEval(comp->comp, ctxt->xpathCtxt);
    if (res != NULL) {
      if (res->type != XPATH_STRING)
        res = xmlXPathConvertString(res);
      if (number)
        res = xmlXPathConvertNumber(res);
    }
    if (res != NULL) {
      res->index = i; /* Save original pos for dupl resolv */
      results[i] = res;
    } else {
      results[i] = NULL;
    }
  }

  ctxt->xpathCtxt->node = oldNode;
  ctxt->xpathCtxt->proximityPosition = oldPos;
  ctxt->xpathCtxt->contextSize = oldSize;
  ctxt->xpathCtxt->nsNr = oldNsNr;
  ctxt->xpathCtxt->namespaces = oldNamespaces;
  ctxt->inst = oldInst;

  return (results);
}

// Custom sort function that uses JS Intl.Collator for string comparison.
// This matches Chrome's behavior for accented characters and case sensitivity.
// https://source.chromium.org/chromium/chromium/src/+/main:third_party/blink/renderer/core/xml/xslt_unicode_sort.cc;l=71;drc=97c0a7967c365a7092885334a52c68d1c43efb91
static void xslt_polyfill_sort_function(xsltTransformContextPtr ctxt,
                                        xmlNodePtr *sorts, int nbsorts) {
  const xsltStylePreComp *comp;
  xmlXPathObjectPtr *resultsTab[XSLT_MAX_SORT];
  xmlXPathObjectPtr *results = NULL, *res;
  xmlNodeSetPtr list = NULL;
  int len = 0;
  int i, j, incr;
  int tst;
  int depth;
  xmlNodePtr node;
  xmlXPathObjectPtr tmp;
  int number[XSLT_MAX_SORT], desc[XSLT_MAX_SORT];
  const char *lang[XSLT_MAX_SORT];
  int lower_first[XSLT_MAX_SORT];

  if ((ctxt == NULL) || (sorts == NULL) || (nbsorts <= 0) ||
      (nbsorts >= XSLT_MAX_SORT)) {
    return;
  }
  if (sorts[0] == NULL) {
    return;
  }
  comp = (const xsltStylePreComp *)sorts[0]->psvi;
  if (comp == NULL) {
    return;
  }
  list = ctxt->nodeList;
  if ((list == NULL) || (list->nodeNr <= 1)) {
    return;
  }

  // Clear JS string cache used for sorting so that recycled heap pointer
  // addresses from prior sorts do not return stale cached strings.
  clear_collate_cache();

  for (j = 0; j < nbsorts; j++) {
    xmlChar *evaluated_lang;
    comp = (const xsltStylePreComp *)sorts[j]->psvi;
    if ((comp->stype == NULL) && (comp->has_stype != 0)) {
      xmlChar *stype =
          xsltEvalAttrValueTemplate(ctxt, sorts[j], BAD_CAST "data-type", NULL);
      number[j] = 0;
      if (stype != NULL) {
        if (xmlStrEqual(stype, (const xmlChar *)"text"))
          ;
        else if (xmlStrEqual(stype, (const xmlChar *)"number"))
          number[j] = 1;
        xmlFree(stype);
      }
    } else {
      number[j] = comp->number;
    }
    if ((comp->order == NULL) && (comp->has_order != 0)) {
      xmlChar *order =
          xsltEvalAttrValueTemplate(ctxt, sorts[j], BAD_CAST "order", NULL);
      desc[j] = 0;
      if (order != NULL) {
        if (xmlStrEqual(order, (const xmlChar *)"descending"))
          desc[j] = 1;
        xmlFree(order);
      }
    } else {
      desc[j] = comp->descending;
    }
    if ((comp->lang == NULL) && (comp->has_lang != 0)) {
      evaluated_lang =
          xsltEvalAttrValueTemplate(ctxt, sorts[j], (xmlChar *)"lang", NULL);
    } else {
      evaluated_lang = (xmlChar *)comp->lang;
    }
    if (evaluated_lang != NULL) {
      lang[j] = (const char *)evaluated_lang;
    } else {
      lang[j] = NULL;
    }
    lower_first[j] = comp->lower_first;
  }

  len = list->nodeNr;

  resultsTab[0] = xslt_polyfill_compute_sort_result(ctxt, sorts[0], number[0]);
  for (i = 1; i < XSLT_MAX_SORT; i++)
    resultsTab[i] = NULL;

  results = resultsTab[0];
  if (results == NULL)
    goto cleanup;

  for (incr = len / 2; incr > 0; incr /= 2) {
    for (i = incr; i < len; i++) {
      j = i - incr;
      if (results[i] == NULL)
        continue;

      while (j >= 0) {
        tst = xslt_polyfill_compare_objects(results[j], results[j + incr],
                                            number[0], desc[0], lang[0],
                                            lower_first[0]);
        if (tst == 0) {
          for (depth = 1; depth < nbsorts; depth++) {
            if (sorts[depth] == NULL)
              break;
            comp = (const xsltStylePreComp *)sorts[depth]->psvi;
            if (comp == NULL)
              break;

            if (resultsTab[depth] == NULL)
              resultsTab[depth] = xslt_polyfill_compute_sort_result(
                  ctxt, sorts[depth], number[depth]);
            res = resultsTab[depth];
            if (res == NULL)
              break;
            tst = xslt_polyfill_compare_objects(
                res[j], res[j + incr], number[depth], desc[depth], lang[depth],
                lower_first[depth]);
            if (tst != 0)
              break;
          }
        }
        if (tst == 0) {
          tst = results[j]->index > results[j + incr]->index;
        }
        if (tst > 0) {
          tmp = results[j];
          results[j] = results[j + incr];
          results[j + incr] = tmp;
          node = list->nodeTab[j];
          list->nodeTab[j] = list->nodeTab[j + incr];
          list->nodeTab[j + incr] = node;
          for (depth = 1; depth < nbsorts; depth++) {
            if (resultsTab[depth] == NULL)
              break;
            res = resultsTab[depth];
            tmp = res[j];
            res[j] = res[j + incr];
            res[j + incr] = tmp;
          }
          j -= incr;
        } else
          break;
      }
    }
  }

cleanup:
  for (j = 0; j < nbsorts; j++) {
    comp = (const xsltStylePreComp *)sorts[j]->psvi;
    if (lang[j] != NULL && (const xmlChar *)lang[j] != comp->lang) {
      xmlFree((xmlChar *)lang[j]);
    }
    if (resultsTab[j] != NULL) {
      for (i = 0; i < len; i++)
        xmlXPathFreeObject(resultsTab[j][i]);
      xmlFree(resultsTab[j]);
    }
  }
}

/**
 * @brief A callback function for libxslt to load external documents.
 *
 * This function is called by libxslt when it encounters an <xsl:import>
 * or <xsl:include> element. It uses the fetch_and_load_document JS function
 * to get the content from the URL and then parses it into an xmlDocPtr.
 *
 * @param URI The URI of the document to load.
 * @param dict The dictionary to use when parsing the document.
 * @param options Parser options.
 * @param ctxt The transformation context (not used).
 * @param type The type of load (document or stylesheet).
 * @return An xmlDocPtr for the loaded document, or NULL on failure.
 */
static xmlDocPtr docLoader(const xmlChar *URI, xmlDictPtr dict, int options,
                           void *ctxt, xsltLoadType type) {
  const char *url = (const char *)URI;

  // Check if this is the stylesheet itself (for document('')).
  // This avoids a redundant fetch and potential Asyncify suspension issues.
  // ctxt is only a transform context for XSLT_LOAD_DOCUMENT.
  if (type == XSLT_LOAD_DOCUMENT) {
    xsltTransformContextPtr tctxt = (xsltTransformContextPtr)ctxt;
    if (tctxt && tctxt->style && tctxt->style->doc) {
      if (URI == NULL || URI[0] == '\0' ||
          (tctxt->style->doc->URL &&
           xmlStrEqual(URI, (const xmlChar *)tctxt->style->doc->URL))) {
        return xmlCopyDoc(tctxt->style->doc, 1);
      }
    }
  }

  printf("Loading external document from URL %s...\n", url);
  const char *content =
      fetch_and_load_document(url, type == XSLT_LOAD_STYLESHEET);
  printf("Done loading %s.\n", url);

  if (content == NULL) {
    return NULL;
  }

  // Parse using the supplied dictionary, as xsltDocDefaultLoaderFunc does.
  // libxslt compares interned names by pointer (e.g. matching xsl:with-param
  // to xsl:param), and an imported stylesheet adopts its document's dict, so
  // parsing with a separate dict makes those comparisons fail.
  xmlDocPtr doc = NULL;
  xmlParserCtxtPtr pctxt = xmlNewParserCtxt();
  if (pctxt) {
    if (dict) {
      xmlDictFree(pctxt->dict);
      pctxt->dict = dict;
      xmlDictReference(dict);
    }
    doc = xmlCtxtReadMemory(pctxt, content, strlen(content), url, "UTF-8",
                            XML_PARSE_HUGE | XML_PARSE_NOCDATA);
    xmlFreeParserCtxt(pctxt);
  }
  if (!doc) {
    printf("XSLT Transformation Error: Failed to parse included document.\n");
  }
  free((void *)content); // The content was allocated by stringToNewUTF8.

  return doc;
}

// Copy of this:
// https://source.chromium.org/chromium/chromium/src/+/main:third_party/blink/renderer/core/xml/xslt_processor_libxslt.cc;l=319;drc=936810fb4d0e0b979b156d5325a52e5b6c40b088
static const char *ResultMIMEType(xmlDocPtr result_doc,
                                  xsltStylesheetPtr sheet) {
  const xmlChar *result_type = NULL;
  XSLT_GET_IMPORT_PTR(result_type, sheet, method);
  if (!result_type && result_doc->type == XML_HTML_DOCUMENT_NODE)
    result_type = (const xmlChar *)"html";

  if (xmlStrEqual(result_type, (const xmlChar *)"html"))
    return "text/html";
  if (xmlStrEqual(result_type, (const xmlChar *)"text"))
    return "text/plain";

  return "application/xml";
}

// Adjust the HTML encoding meta tag to match Chrome's behavior.
// Libxslt's default behavior for HTML output is to insert <meta
// charset="UTF-8">. However, Chrome inserts <meta http-equiv="Content-Type"
// content="text/html; charset=UTF-8"> This function checks if the output method
// is HTML, and if so, ensures that the HEAD element contains the http-equiv
// meta tag. If we insert it here, libxslt (via libxml2) will detect it and
// update it, rather than inserting a new <meta charset="..."> tag.
static void adjust_html_encoding_meta(xmlDocPtr doc, xsltStylesheetPtr style) {
  const xmlChar *method;
  XSLT_GET_IMPORT_PTR(method, style, method);

  if ((method == NULL) && (doc->type == XML_HTML_DOCUMENT_NODE))
    method = (const xmlChar *)"html";

  if (method == NULL || !xmlStrEqual(method, (const xmlChar *)"html")) {
    return;
  }

  // Find HEAD
  xmlNodePtr head = NULL;
  xmlNodePtr cur = doc->children;
  while (cur) {
    if (cur->type == XML_ELEMENT_NODE &&
        xmlStrcasecmp(cur->name, (const xmlChar *)"html") == 0) {
      xmlNodePtr child = cur->children;
      while (child) {
        if (child->type == XML_ELEMENT_NODE &&
            xmlStrcasecmp(child->name, (const xmlChar *)"head") == 0) {
          head = child;
          break;
        }
        child = child->next;
      }
      break;
    }
    cur = cur->next;
  }

  if (!head)
    return;

  // Check existing meta tags
  xmlNodePtr child = head->children;
  int has_encoding = 0;
  while (child) {
    if (child->type == XML_ELEMENT_NODE &&
        xmlStrcasecmp(child->name, (const xmlChar *)"meta") == 0) {
      xmlChar *val = xmlGetProp(child, (const xmlChar *)"charset");
      if (val) {
        has_encoding = 1;
        xmlFree(val);
        break;
      }
      val = xmlGetProp(child, (const xmlChar *)"http-equiv");
      if (val) {
        if (xmlStrcasecmp(val, (const xmlChar *)"Content-Type") == 0) {
          has_encoding = 1;
        }
        xmlFree(val);
        if (has_encoding)
          break;
      }
    }
    child = child->next;
  }

  if (!has_encoding) {
    const xmlChar *encoding;
    XSLT_GET_IMPORT_PTR(encoding, style, encoding);
    if (encoding == NULL)
      encoding = (const xmlChar *)"UTF-8";

    // Construct content string: text/html; charset=ENCODING
    xmlChar *contentValue = xmlStrdup((const xmlChar *)"text/html; charset=");
    contentValue = xmlStrcat(contentValue, encoding);

    xmlNodePtr meta = xmlNewDocNode(doc, NULL, (const xmlChar *)"meta", NULL);
    xmlNewProp(meta, (const xmlChar *)"http-equiv",
               (const xmlChar *)"Content-Type");
    xmlNewProp(meta, (const xmlChar *)"content", contentValue);
    xmlFree(contentValue);

    if (head->children) {
      xmlAddPrevSibling(head->children, meta);
    } else {
      xmlAddChild(head, meta);
    }
  }
}

// In libxml2's HTML serializer (htmlNodeDumpInternal in HTMLtree.c), entering
// a raw-text element like <script> or <style> sets `isRaw = 1`, but finishing
// any child element inside it (e.g. an unescaped <div> inside a JS template
// literal in <script>) unconditionally resets `isRaw = 0` for all subsequent
// sibling text nodes of the <script>. Mark text nodes inside HTML <script> and
// <style> elements with `xmlStringTextNoenc` so libxml2 keeps writing them
// unescaped.
static void mark_raw_text_descendants(xmlNodePtr root) {
  xmlNodePtr cur = root->children;
  while (cur != NULL) {
    if (cur->type == XML_TEXT_NODE) {
      cur->name = xmlStringTextNoenc;
    }
    if (cur->children != NULL) {
      cur = cur->children;
      continue;
    }
    while (cur != root) {
      if (cur->next != NULL) {
        cur = cur->next;
        break;
      }
      cur = cur->parent;
    }
    if (cur == root)
      break;
  }
}

static void preserve_html_raw_text_elements(xmlDocPtr doc,
                                            xsltStylesheetPtr style) {
  const xmlChar *method;
  XSLT_GET_IMPORT_PTR(method, style, method);

  if ((method == NULL) && (doc->type == XML_HTML_DOCUMENT_NODE))
    method = (const xmlChar *)"html";

  if (method == NULL || !xmlStrEqual(method, (const xmlChar *)"html")) {
    return;
  }

  xmlNodePtr cur = doc->children;
  while (cur != NULL) {
    if (cur->type == XML_ELEMENT_NODE && cur->ns == NULL &&
        cur->name != NULL &&
        (xmlStrcasecmp(cur->name, (const xmlChar *)"script") == 0 ||
         xmlStrcasecmp(cur->name, (const xmlChar *)"style") == 0)) {
      mark_raw_text_descendants(cur);
    } else if (cur->children != NULL) {
      cur = cur->children;
      continue;
    }
    while (cur != NULL) {
      if (cur->next != NULL) {
        cur = cur->next;
        break;
      }
      cur = cur->parent;
      if (cur == (xmlNodePtr)doc) {
        cur = NULL;
        break;
      }
    }
  }
}

/**
 * @brief Transforms an XML string using an XSLT string.
 *
 * This function is exposed to JavaScript. It takes XML and XSLT content as
 * strings, performs the transformation, and returns the result as a string. It
 * also accepts an array of strings for XSLT parameters.
 *
 * IMPORTANT: The returned string is allocated in the WASM module's memory
 * and must be freed from the JavaScript side by calling `_free()`.
 *
 * @param xml_content A string containing the source XML document.
 * @param xslt_content A string containing the XSLT stylesheet.
 * @param params An array of key-value pairs for XSLT parameters, terminated by
 * NULL. Example: ["param1", "'value1'", "param2", "'value2'", NULL]
 * @param out_mime_type A pointer to a buffer (at least 32 bytes) where the
 * output MIME type will be written.
 * @param default_html If non-zero, default to HTML output when the stylesheet
 * does not explicitly declare an <xsl:output method> (matching native
 * transformToFragment for HTML target documents).
 * @return A pointer to a new string containing the transformed document, or
 * NULL on error.
 */
EMSCRIPTEN_KEEPALIVE
char *transform(const char *xml_content, int xml_len, const char *xslt_content,
                int xslt_len, const char **params, const char *xslt_url,
                char *out_mime_type, int default_html) {
  xmlDocPtr xml_doc = NULL;
  xmlDocPtr xslt_doc = NULL;
  xsltStylesheetPtr xslt_sheet = NULL;
  xmlDocPtr result_doc = NULL;
  xsltTransformContextPtr ctxt = NULL;
  xsltSecurityPrefsPtr sec_prefs = NULL;
  char *result_string = NULL;

  // Initialize the XML library. This is important for thread safety.
  xmlInitParser();

  // Clear JS string cache used for sorting
  void clear_collate_cache();
  clear_collate_cache();

  // Enable EXSLT functions.
  exsltRegisterAll();

  // Set our custom document loader.
  xsltSetLoaderFunc(docLoader);

  // Set our error handlers.
  generic_errors_len = 0;
  xmlSetStructuredErrorFunc(NULL, log_structured_error);
  xmlSetGenericErrorFunc(NULL, buffer_generic_error);
  xsltSetGenericErrorFunc(NULL, buffer_generic_error);

  // Parse the input strings into libxml2 documents using their known length.
  // XML_PARSE_NOCDATA merges CDATA sections into adjacent text nodes, matching
  // the XPath 1.0 data model and native browser XSLT.
  xml_doc = xmlReadMemory(xml_content, xml_len, "xml", "UTF-8",
                          XML_PARSE_HUGE | XML_PARSE_NOCDATA);
  if (xml_doc == NULL) {
    printf("XSLT Transformation Error: Failed to parse XML document.\n");
    goto cleanup;
  }

  xslt_doc = xmlReadMemory(xslt_content, xslt_len, xslt_url, "UTF-8",
                           XSLT_PARSE_OPTIONS | XML_PARSE_HUGE);
  if (xslt_doc == NULL) {
    printf("XSLT Transformation Error: Failed to parse XSLT document.\n");
    goto cleanup;
  }

  xslt_sheet = xsltParseStylesheetDoc(xslt_doc);
  if (xslt_sheet == NULL) {
    // xsltParseStylesheetDoc frees xslt_doc on success, so we only free it on
    // failure.
    xmlFreeDoc(xslt_doc);
    printf("XSLT Transformation Error: Failed to parse XSLT stylesheet from "
           "document.\n");
    goto cleanup;
  }
  // No need to free xslt_doc separately from here on, it's owned by xslt_sheet.

  // If targeting an HTML fragment and the stylesheet did not declare an output
  // method, default to HTML output (matching Blink, WebKit, and Gecko).
  if (default_html) {
    const xmlChar *declared_method = NULL;
    XSLT_GET_IMPORT_PTR(declared_method, xslt_sheet, method);
    if (declared_method == NULL) {
      xslt_sheet->method = xmlCharStrdup("html");
    }
  }

  // 1. Omit the XML declaration (e.g., <?xml version="1.0"?>) from the output.
  xslt_sheet->omitXmlDeclaration = 1;

  // 2. Double the number of max variables xslt uses internally.
  xsltMaxVars = 20000;

  // 3. Create a new transformation context.
  ctxt = xsltNewTransformContext(xslt_sheet, xml_doc);
  if (ctxt == NULL) {
    printf("XSLT Transformation Error: Failed to create XSLT transformation "
           "context.\n");
    goto cleanup;
  }

  // Use our custom sort function that matches Chrome's behavior.
  xsltSetCtxtSortFunc(ctxt, xslt_polyfill_sort_function);

  // 4. Set up security preferences to disable file and network access.
  sec_prefs = xsltNewSecurityPrefs();
  if (sec_prefs == NULL) {
    printf("XSLT Transformation Error: Failed to create XSLT security "
           "preferences.\n");
    goto cleanup;
  }
  xsltSetSecurityPrefs(sec_prefs, XSLT_SECPREF_WRITE_FILE, xsltSecurityForbid);
  xsltSetSecurityPrefs(sec_prefs, XSLT_SECPREF_CREATE_DIRECTORY,
                       xsltSecurityForbid);
  xsltSetSecurityPrefs(sec_prefs, XSLT_SECPREF_WRITE_NETWORK,
                       xsltSecurityForbid);
  // We don't forbid reading files or from the network, because our custom
  // loader needs to be able to do that. The security is handled by the
  // browser's same-origin policy in fetch().

  if (xsltSetCtxtSecurityPrefs(sec_prefs, ctxt) != 0) {
    printf("XSLT Transformation Error: Failed to set security preferences on "
           "context.\n");
    goto cleanup;
  }

  // 5. Apply the transformation using the configured context and parameters.
  // xsltQuoteUserParams treats values as literal strings rather than XPath
  // expressions, so values containing single quotes are handled correctly.
  if (params != NULL) {
    if (xsltQuoteUserParams(ctxt, params) != 0) {
      printf("XSLT Transformation Error: Failed to set user parameters.\n");
      goto cleanup;
    }
  }
  result_doc = xsltApplyStylesheetUser(xslt_sheet, xml_doc,
                                       NULL, NULL, NULL, ctxt);
  if (result_doc == NULL) {
    printf("XSLT Transformation Error: Failed to apply stylesheet to XML "
           "document (see console logs).\n");
    goto cleanup;
  }

  // Determine the MIME type using the helper function
  const char *mime = ResultMIMEType(result_doc, xslt_sheet);
  strncpy(out_mime_type, mime, 32);
  out_mime_type[31] = '\0';

  // 6. Ensure the HTML meta tag for encoding is in the Chrome/Blink format,
  // and preserve raw text inside HTML <script> and <style> elements.
  adjust_html_encoding_meta(result_doc, xslt_sheet);
  preserve_html_raw_text_elements(result_doc, xslt_sheet);

  // 7. Serialize the result document to a string. Like Chromium, use an
  // output buffer with no encoder, so the result is always UTF-8. (The JS side
  // decodes it as UTF-8.) xsltSaveResultToString() would instead convert the
  // result to the <xsl:output encoding>, e.g. windows-1255.
  xmlChar *result_buffer = NULL;
  xmlOutputBufferPtr output_buf = xmlAllocOutputBuffer(NULL);
  if (output_buf) {
    xsltSaveResultTo(output_buf, result_doc, xslt_sheet);
    // This is an empty string (not NULL) if there was no output.
    result_buffer = xmlStrndup(xmlOutputBufferGetContent(output_buf),
                               (int)xmlOutputBufferGetSize(output_buf));
    xmlOutputBufferClose(output_buf);
  }

  if (!result_buffer) {
    printf("XSLT Transformation Error: Failed to serialize result document to "
           "string.\n");
    goto cleanup;
  }

  // The result_buffer was allocated by libxml2. We will return it directly.
  result_string = (char *)result_buffer;

cleanup:
  // Clean up all the allocated resources in reverse order of creation.
  if (result_doc != xml_doc)
    xmlFreeDoc(result_doc); // Don't double-free if transform was identity
  if (sec_prefs)
    xsltFreeSecurityPrefs(sec_prefs);
  if (ctxt)
    xsltFreeTransformContext(ctxt);
  if (xslt_sheet)
    xsltFreeStylesheet(xslt_sheet);
  if (xml_doc)
    xmlFreeDoc(xml_doc);

  // Unset the loader function.
  xsltSetLoaderFunc(NULL);

  // Log the buffered messages if the transformation failed, and unset the
  // error handlers.
  if (!result_string && generic_errors_len > 0) {
    log_to_console(XML_ERR_ERROR, generic_errors, NULL, 0);
  }
  free(generic_errors);
  generic_errors = NULL;
  generic_errors_len = 0;
  xmlSetStructuredErrorFunc(NULL, NULL);
  xmlSetGenericErrorFunc(NULL, NULL);
  xsltSetGenericErrorFunc(NULL, NULL);

  // Return the allocated string (or NULL on failure).
  return result_string;
}
