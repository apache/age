/*
 * Licensed to the Apache Software Foundation (ASF) under one
 * or more contributor license agreements.  See the NOTICE file
 * distributed with this work for additional information
 * regarding copyright ownership.  The ASF licenses this file
 * to you under the Apache License, Version 2.0 (the
 * "License"); you may not use this file except in compliance
 * with the License.  You may obtain a copy of the License at
 *
 * http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing,
 * software distributed under the License is distributed on an
 * "AS IS" BASIS, WITHOUT WARRANTIES OR CONDITIONS OF ANY
 * KIND, either express or implied.  See the License for the
 * specific language governing permissions and limitations
 * under the License.
 */

/*
 * Regression test for issue #2450.
 *
 * A GENERATED ALWAYS ... STORED column (or any user-added column) on a label
 * table adds an attribute AGE's CREATE/MERGE/SET paths do not populate. The
 * slot's tuple descriptor is the full relation descriptor, so heap_form_tuple()
 * used to read the uninitialized slot entry and segfault. AGE now null-inits the
 * entity slot and computes stored generated columns before materializing the
 * tuple. Generated columns must be computed on insert and recomputed on update;
 * plain user columns must default to NULL rather than crash.
 */

LOAD 'age';
SET search_path TO ag_catalog;

SELECT create_graph('generated_columns');

--
-- GENERATED ALWAYS ... STORED column on a vertex label
--
SELECT create_vlabel('generated_columns', 'Product');
ALTER TABLE generated_columns."Product"
    ADD COLUMN category varchar(25)
    GENERATED ALWAYS AS (agtype_access_operator(properties, '"category"')) STORED;

-- CREATE: the generated column is computed from the new properties
SELECT * FROM cypher('generated_columns', $$
    CREATE (p:Product {category: 'disk', type: 'M1234'}) RETURN p
$$) AS (p agtype);

-- CREATE where the generation expression yields NULL (no such key)
SELECT * FROM cypher('generated_columns', $$
    CREATE (p:Product {type: 'no-cat'}) RETURN p
$$) AS (p agtype);

-- MERGE also computes the generated column
SELECT * FROM cypher('generated_columns', $$
    MERGE (p:Product {category: 'merged'}) RETURN p
$$) AS (p agtype);

-- MERGE again on the same pattern must MATCH (not re-insert); this exercises the
-- matched path where the slot is intentionally left uncleared (issue #2450)
SELECT * FROM cypher('generated_columns', $$
    MERGE (p:Product {category: 'merged'}) RETURN p
$$) AS (p agtype);

-- SET recomputes the generated column from the updated properties
SELECT * FROM cypher('generated_columns', $$
    MATCH (p:Product {category: 'disk'}) SET p.category = 'ssd', p.note = 'x' RETURN p
$$) AS (p agtype);

-- The stored generated column always mirrors properties.category
SELECT category, properties FROM generated_columns."Product" ORDER BY category NULLS LAST;

-- Exercise generated columns through multi-row CREATE, SET, and MERGE.
SELECT * FROM cypher('generated_columns', $$
    UNWIND ['batch-a', 'batch-b', 'batch-c'] AS category
    CREATE (p:Product {category: category, batch: 'create'})
    RETURN count(p)
$$) AS (count agtype);

SELECT * FROM cypher('generated_columns', $$
    MATCH (p:Product)
    SET p.checked = true
    RETURN count(p)
$$) AS (count agtype);

SELECT * FROM cypher('generated_columns', $$
    UNWIND ['merge-a', 'merge-b', 'merge-c'] AS category
    MERGE (p:Product {category: category})
      ON CREATE SET p.batch = 'merge-create'
    RETURN count(p)
$$) AS (count agtype);

SELECT * FROM cypher('generated_columns', $$
    UNWIND ['merge-a', 'merge-b', 'merge-c'] AS category
    MERGE (p:Product {category: category})
      ON MATCH SET p.batch = 'merge-match'
    RETURN count(p)
$$) AS (count agtype);

SELECT count(*) AS rows,
       bool_and(category IS NOT DISTINCT FROM
                agtype_access_operator(properties, '"category"')::varchar(25)) AS synchronized
FROM generated_columns."Product";

--
-- GENERATED ALWAYS ... STORED column on an edge label
--
SELECT create_elabel('generated_columns', 'REL');
ALTER TABLE generated_columns."REL"
    ADD COLUMN kind varchar(25)
    GENERATED ALWAYS AS (agtype_access_operator(properties, '"kind"')) STORED;

SELECT * FROM cypher('generated_columns', $$
    CREATE (:Product {category: 'a'})-[r:REL {kind: 'link'}]->(:Product {category: 'b'})
    RETURN r
$$) AS (r agtype);

SELECT kind FROM generated_columns."REL";

--
-- Plain (non-generated) user column: must not crash; defaults to NULL
--
SELECT create_vlabel('generated_columns', 'Plain');
ALTER TABLE generated_columns."Plain" ADD COLUMN tag text;

SELECT * FROM cypher('generated_columns', $$
    CREATE (p:Plain {n: 1}) RETURN p
$$) AS (p agtype);

SELECT * FROM cypher('generated_columns', $$
    MATCH (p:Plain) SET p.n = 2 RETURN p
$$) AS (p agtype);

SELECT properties, tag FROM generated_columns."Plain";

--
-- Generated column referencing the tableoid system column: the entity slot must
-- carry tts_tableOid before the generated columns are computed, otherwise the
-- expression sees InvalidOid instead of the label table's OID (issue #2450).
--
SELECT create_vlabel('generated_columns', 'T');
ALTER TABLE generated_columns."T"
    ADD COLUMN tbl oid GENERATED ALWAYS AS (tableoid) STORED;

SELECT * FROM cypher('generated_columns', $$
    CREATE (n:T {k: 1}) RETURN n
$$) AS (n agtype);

SELECT * FROM cypher('generated_columns', $$
    MATCH (n:T) SET n.k = 2 RETURN n
$$) AS (n agtype);

-- tbl must equal the real label-table OID on both the CREATE and SET paths
SELECT tbl = 'generated_columns."T"'::regclass::oid AS tableoid_ok
FROM generated_columns."T";

-- Exercise SET and DELETE on stored and virtual generated columns.
SELECT create_vlabel('generated_columns', 'DeleteStored');
ALTER TABLE generated_columns."DeleteStored"
    ADD COLUMN marker integer GENERATED ALWAYS AS (1) STORED;

SELECT * FROM cypher('generated_columns', $$
    UNWIND [1, 2, 3] AS ident
    CREATE (n:DeleteStored {id: ident})
    RETURN count(n)
$$) AS (count agtype);

SELECT * FROM cypher('generated_columns', $$
    MATCH (n:DeleteStored)
    DELETE n
$$) AS (n agtype);

SELECT count(*) FROM generated_columns."DeleteStored";

SELECT create_vlabel('generated_columns', 'DeleteVirtual');
ALTER TABLE generated_columns."DeleteVirtual"
    ADD COLUMN marker integer GENERATED ALWAYS AS (1) VIRTUAL;

SELECT * FROM cypher('generated_columns', $$
    UNWIND [1, 2, 3] AS ident
    CREATE (n:DeleteVirtual {id: ident})
    RETURN count(n)
$$) AS (count agtype);

SELECT * FROM cypher('generated_columns', $$
    MATCH (n:DeleteVirtual)
    SET n.checked = true
    RETURN count(n)
$$) AS (count agtype);

SELECT bool_and(marker = 1) AS virtual_ok
FROM generated_columns."DeleteVirtual";

SELECT * FROM cypher('generated_columns', $$
    MATCH (n:DeleteVirtual)
    DELETE n
    RETURN count(n)
$$) AS (count agtype);

SELECT count(*) FROM generated_columns."DeleteVirtual";

--
-- Issue #2583: reads must accept extra label columns too.
--
-- The VLE global graph loader and get_vertex() (used by startNode/endNode)
-- required a vertex table to have exactly 2 columns and an edge table exactly
-- 4, so once #2450 let rows land in such labels, reading them failed with
-- "Invalid number of attributes". MERGE told vertex from edge labels by column
-- count, so a vertex label with two extra columns was taken for an edge label.
--
SELECT create_vlabel('generated_columns', 'VleProduct');
SELECT create_elabel('generated_columns', 'VleHave');
ALTER TABLE generated_columns."VleProduct"
    ADD COLUMN category varchar(25)
    GENERATED ALWAYS AS (agtype_access_operator(properties, '"category"')) STORED;
ALTER TABLE generated_columns."VleHave"
    ADD COLUMN note text;

SELECT * FROM cypher('generated_columns', $$
    CREATE (p1:VleProduct {category: 'device', type: 'D123', version: 1})
    CREATE (p2:VleProduct {category: 'cpu', type: 'I123', version: 1})
    CREATE (p3:VleProduct {category: 'chip', type: 'C123', version: 1})
    CREATE (p1)-[:VleHave]->(p2)
    CREATE (p2)-[:VleHave]->(p3)
$$) AS (a agtype);

-- the query from the issue
SELECT * FROM cypher('generated_columns', $$
    MATCH (:VleProduct {category: 'device', type: 'D123', version: 1})
          -[:VleHave*1..]->(product:VleProduct)
    RETURN product.type ORDER BY product.type
$$) AS (type agtype);

-- zero-hop lower bound includes the start vertex
SELECT * FROM cypher('generated_columns', $$
    MATCH (:VleProduct {type: 'D123'})-[:VleHave*0..]->(p:VleProduct)
    RETURN p.type ORDER BY p.type
$$) AS (type agtype);

-- path length through a VLE
SELECT * FROM cypher('generated_columns', $$
    MATCH p = (:VleProduct {type: 'D123'})-[:VleHave*]->(:VleProduct {type: 'C123'})
    RETURN length(p)
$$) AS (len agtype);

-- startNode/endNode go through get_vertex()
SELECT * FROM cypher('generated_columns', $$
    MATCH ()-[e:VleHave]->()
    RETURN startNode(e).type, endNode(e).type ORDER BY startNode(e).type
$$) AS (s agtype, e agtype);

-- a vertex label with four columns is still a vertex label to MERGE
ALTER TABLE generated_columns."VleProduct" ADD COLUMN extra int;
SELECT * FROM cypher('generated_columns', $$
    MERGE (p:VleProduct {category: 'gpu', type: 'G123', version: 1})
    RETURN p.type
$$) AS (type agtype);

SELECT category FROM generated_columns."VleProduct" ORDER BY category;

-- MERGE still rejects a label of the wrong kind
SELECT * FROM cypher('generated_columns', $$
    MERGE (p:VleHave {x: 1})
    RETURN p
$$) AS (p agtype);
SELECT * FROM cypher('generated_columns', $$
    MERGE (:VleProduct {type: 'D123'})-[e:VleProduct]->(:VleProduct {type: 'C123'})
    RETURN e
$$) AS (e agtype);

--
-- Cleanup
--
SELECT drop_graph('generated_columns', true);
