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

LOAD 'age';
SET search_path TO ag_catalog;

SELECT create_graph('cypher_set');

SELECT * FROM cypher('cypher_set', $$CREATE (:v)$$) AS (a agtype);
SELECT * FROM cypher('cypher_set', $$CREATE (:v {i: 0, j: 5, a: 0})$$) AS (a agtype);
SELECT * FROM cypher('cypher_set', $$CREATE (:v {i: 1})$$) AS (a agtype);

--Simple SET test case
SELECT * FROM cypher('cypher_set', $$MATCH (n) SET n.i = 3$$) AS (a agtype);

SELECT * FROM cypher('cypher_set', $$MATCH (n) WHERE n.j = 5 SET n.i = NULL RETURN n$$) AS (a agtype);
SELECT * FROM cypher('cypher_set', $$MATCH (n) RETURN n$$) AS (a agtype);

SELECT * FROM cypher('cypher_set', $$MATCH (n) SET n.i = NULL RETURN n$$) AS (a agtype);
SELECT * FROM cypher('cypher_set', $$MATCH (n) RETURN n$$) AS (a agtype);

SELECT * FROM cypher('cypher_set', $$MATCH (n) SET n.i = 3 RETURN n$$) AS (a agtype);
SELECT * FROM cypher('cypher_set', $$MATCH (n) RETURN n$$) AS (a agtype);

--Test assigning properties to rand() and pi()
SELECT * FROM cypher('cypher_set', $$MATCH (n) SET n.i = rand() RETURN n.i < 1 AND n.i >= 0$$) AS (a agtype);
SELECT * FROM cypher('cypher_set', $$MATCH (n) SET n.i = pi() RETURN n$$) AS (a agtype);

--Handle Inheritance
SELECT * FROM cypher('cypher_set', $$CREATE ()$$) AS (a agtype);
SELECT * FROM cypher('cypher_set', $$MATCH (n) SET n.i = 3 RETURN n$$) AS (a agtype);
SELECT * FROM cypher('cypher_set', $$MATCH (n) RETURN n$$) AS (a agtype);

--Validate Paths are updated
SELECT * FROM cypher('cypher_set', $$MATCH (n) CREATE (n)-[:e {j:20}]->(:other_v {k:10}) RETURN n$$) AS (a agtype);
SELECT * FROM cypher('cypher_set', $$MATCH p=(n)-[]->() SET n.i = 50 RETURN p$$) AS (a agtype);

--Edges
SELECT * FROM cypher('cypher_set', $$MATCH ()-[n]-(:other_v) SET n.i = 3 RETURN n$$) AS (a agtype);
SELECT * FROM cypher('cypher_set', $$MATCH ()-[n]->(:other_v) RETURN n$$) AS (a agtype);

SELECT * FROM cypher('cypher_set', $$
        MATCH (n {j: 5})
        SET n.y = 50
        SET n.z = 99
        RETURN n
$$) AS (a agtype);

SELECT * FROM cypher('cypher_set', $$
        MATCH (n {j: 5})
        SET n.y = 53
        SET n.y = 50
        SET n.z = 99
        SET n.arr = [n.y, n.z]
        RETURN n
$$) AS (a agtype);

SELECT * FROM cypher('cypher_set', $$
        MATCH (n {j: 5})
        REMOVE n.arr
        RETURN n
$$) AS (a agtype);

SELECT * FROM cypher('cypher_set', $$
        MATCH (n {j: 5})
        RETURN n
$$) AS (a agtype);

--Create a loop and see that set can work after create
SELECT * FROM cypher('cypher_set', $$
	MATCH (n {j: 5})
	CREATE p=(n)-[e:e {j:34}]->(n)
	SET n.y = 99
	RETURN n, p
$$) AS (a agtype, b agtype);

--Create a loop and see that set can work after create
SELECT * FROM cypher('cypher_set', $$
	CREATE ()-[e:e {j:34}]->()
	SET e.y = 99
	RETURN e
$$) AS (a agtype);

SELECT * FROM cypher('cypher_set', $$
        MATCH (n)
        MATCH (n)-[e:e {j:34}]->()
        SET n.y = 1
        RETURN n
$$) AS (a agtype);

SELECT * FROM cypher('cypher_set', $$
        MATCH (n)
        MATCH ()-[e:e {j:34}]->(n)
        SET n.y = 2
        RETURN n
$$) AS (a agtype);

-- Test that SET works with nodes(path) and relationships(path)

SELECT * FROM cypher('cypher_set', $$
        MATCH p=(n)-[e:e {j:34}]->()
        WITH nodes(p) AS ns
        WITH ns[0] AS n
        SET n.k = 99
        SET n.k = 999
        RETURN n
$$) AS (a agtype);

SELECT * FROM cypher('cypher_set', $$
        MATCH p=(n)-[e:e {j:34}]->()
        WITH relationships(p) AS rs
        WITH rs[0] AS r
        SET r.l = 99
        SET r.l = 999
        RETURN r
$$) AS (a agtype);

SELECT * FROM cypher('cypher_set', $$
        MATCH p=(n)-[e:e {j:34}]->()
        REMOVE n.k, e.l
        RETURN p
$$) AS (a agtype);

SELECT * FROM cypher('cypher_set', $$MATCH (n)-[]->(n) SET n.y = 99 RETURN n$$) AS (a agtype);

SELECT * FROM cypher('cypher_set', $$MATCH (n) MATCH (n)-[]->(m) SET n.t = 150 RETURN n$$) AS (a agtype);

-- prepared statements
PREPARE p_1 AS SELECT * FROM cypher('cypher_set', $$MATCH (n) SET n.i = 3 RETURN n $$) AS (a agtype);
EXECUTE p_1;

EXECUTE p_1;

PREPARE p_2 AS SELECT * FROM cypher('cypher_set', $$MATCH (n) SET n.i = $var_name RETURN n $$, $1) AS (a agtype);
EXECUTE p_2('{"var_name": 4}');

EXECUTE p_2('{"var_name": 6}');

CREATE FUNCTION set_test()
RETURNS TABLE(vertex agtype)
LANGUAGE plpgsql
VOLATILE
AS $BODY$
BEGIN
	RETURN QUERY SELECT * FROM cypher('cypher_set', $$MATCH (n) SET n.i = 7 RETURN n $$) AS (a agtype);
END
$BODY$;

SELECT set_test();

SELECT set_test();

--
-- Updating multiple fields
--
SELECT * FROM cypher('cypher_set', $$MATCH (n) SET n.i = 3, n.j = 5 RETURN n $$) AS (a agtype);

SELECT * FROM cypher('cypher_set', $$MATCH (n)-[m]->(n) SET m.y = n.y RETURN n, m$$) AS (a agtype, b agtype);

--Errors
SELECT * FROM cypher('cypher_set', $$SET n.i = NULL$$) AS (a agtype);

SELECT * FROM cypher('cypher_set', $$MATCH (n) SET wrong_var.i = 3$$) AS (a agtype);

SELECT * FROM cypher('cypher_set', $$MATCH (n) SET i = 3$$) AS (a agtype);

--
-- SET refactor regression tests
--

-- INSERT INTO
CREATE TABLE tbl (result agtype);

SELECT * FROM cypher('cypher_set', $$CREATE (u:vertices) $$) AS (result agtype);
SELECT * FROM cypher('cypher_set', $$CREATE (u:begin)-[:edge]->(v:end) $$) AS (result agtype);
SELECT * FROM cypher('cypher_set', $$MATCH (u:vertices) return u $$) AS (result agtype);
SELECT * FROM cypher('cypher_set', $$MATCH (u:begin)-[:edge]->(v:end) return u, v $$) AS (u agtype, v agtype);

INSERT INTO tbl (SELECT * FROM cypher('cypher_set', $$MATCH (u:vertices) SET u.i = 7 return u $$) AS (result agtype));
INSERT INTO tbl (SELECT * FROM cypher('cypher_set', $$MATCH (u:vertices) SET u.i = 13 return u $$) AS (result agtype));

SELECT * FROM tbl;

SELECT * FROM cypher('cypher_set', $$MATCH (u:vertices) return u $$) AS (result agtype);

BEGIN;
SELECT * FROM cypher('cypher_set', $$MATCH (u:vertices) SET u.i = 1, u.j = 3, u.k = 5 return u $$) AS (result agtype);
SELECT * FROM cypher('cypher_set', $$MATCH (u:vertices) return u $$) AS (result agtype);

SELECT * FROM cypher('cypher_set', $$MATCH (u:vertices) SET u.i = 2, u.j = 4, u.k = 6 return u $$) AS (result agtype);
SELECT * FROM cypher('cypher_set', $$MATCH (u:vertices) return u $$) AS (result agtype);

SELECT * FROM cypher('cypher_set', $$MATCH (u:vertices) SET u.i = 3, u.j = 6, u.k = 9 return u $$) AS (result agtype);
SELECT * FROM cypher('cypher_set', $$MATCH (u:vertices) return u $$) AS (result agtype);

SELECT * FROM cypher('cypher_set', $$MATCH (u:begin)-[:edge]->(v:end) SET u.i = 1, v.i = 2, u.j = 3, v.j = 4 return u, v $$) AS (u agtype, v agtype);
SELECT * FROM cypher('cypher_set', $$MATCH (u:begin)-[:edge]->(v:end) return u, v $$) AS (u agtype, v agtype);

SELECT * FROM cypher('cypher_set', $$MATCH (u:begin)-[:edge]->(v:end) SET u.i = 2, v.i = 1, u.j = 4, v.j = 3 return u, v $$) AS (u agtype, v agtype);
SELECT * FROM cypher('cypher_set', $$MATCH (u:begin)-[:edge]->(v:end) return u, v $$) AS (u agtype, v agtype);
END;

SELECT * FROM cypher('cypher_set', $$MATCH (u:vertices) return u $$) AS (result agtype);
SELECT * FROM cypher('cypher_set', $$MATCH (u:begin)-[:edge]->(v:end) return u, v $$) AS (u agtype, v agtype);

-- test lists
SELECT * FROM cypher('cypher_set', $$MATCH (n) SET n.i = [3, 'test', [1, 2, 3], {id: 1}, 1.0, 1.0::numeric] RETURN n$$) AS (a agtype);

SELECT * FROM cypher('cypher_set', $$MATCH (n) RETURN n$$) AS (a agtype);

-- test that lists get updated in paths
SELECT * FROM cypher('cypher_set', $$MATCH p=(u:begin)-[:edge]->(v:end) SET u.i = [1, 2, 3] return u, p $$) AS (u agtype, p agtype);

SELECT * FROM cypher('cypher_set', $$MATCH p=(u:begin)-[:edge]->(v:end) return u, p $$) AS (u agtype, p agtype);

-- test empty lists
SELECT * FROM cypher('cypher_set', $$MATCH (n) SET n.i = [] RETURN n$$) AS (a agtype);

SELECT * FROM cypher('cypher_set', $$MATCH (n) RETURN n$$) AS (a agtype);

-- test maps
SELECT * FROM cypher('cypher_set', $$MATCH (n) SET n.i = {prop1: 3, prop2:'test', prop3: [1, 2, 3], prop4: {id: 1}, prop5: 1.0, prop6:1.0::numeric} RETURN n$$) AS (a agtype);

SELECT * FROM cypher('cypher_set', $$MATCH (n) RETURN n$$) AS (a agtype);

-- test maps in paths
SELECT * FROM cypher('cypher_set', $$MATCH p=(u:begin)-[:edge]->(v:end) SET u.i = {prop1: 1, prop2: 2, prop3: 3} return u, p $$) AS (u agtype, p agtype);

SELECT * FROM cypher('cypher_set', $$MATCH p=(u:begin)-[:edge]->(v:end) return u, p $$) AS (u agtype, p agtype);

-- test empty maps
SELECT * FROM cypher('cypher_set', $$MATCH (n) SET n.i = {} RETURN n$$) AS (a agtype);

SELECT * FROM cypher('cypher_set', $$MATCH (n) RETURN n$$) AS (a agtype);

--
-- Test entire property update
--
SELECT * FROM create_graph('cypher_set_1');

SELECT * FROM cypher('cypher_set_1', $$ CREATE (a:Andy {name:'Andy', age:36, hungry:true}) $$) AS (a agtype);
SELECT * FROM cypher('cypher_set_1', $$ CREATE (a:Peter {name:'Peter', age:34}) $$) AS (a agtype);
SELECT * FROM cypher('cypher_set_1', $$ CREATE (a:Kevin {name:'Kevin', age:32, hungry:false}) $$) AS (a agtype);
SELECT * FROM cypher('cypher_set_1', $$ CREATE (a:Matt {name:'Matt', city:'Toronto'}) $$) AS (a agtype);
SELECT * FROM cypher('cypher_set_1', $$ CREATE (a:Juan {name:'Juan', role:'admin'}) $$) AS (a agtype);
SELECT * FROM cypher('cypher_set_1', $$ CREATE (a:Robert {name:'Robert', role:'manager', city:'London'}) $$) AS (a agtype);
SELECT * FROM cypher('cypher_set_1',$$ CREATE (a: VertexA {map: {a: 1, b: {c: 2, d: []}, c: [{d: -100, e: []}]}, list: [1, "string", [{a: []}, [[1, 2]]]], bool: true, num: -1.9::numeric, str: "string"})$$) as (a agtype);

-- test copying properties between entities
SELECT * FROM cypher('cypher_set_1', $$
    MATCH (at {name: 'Andy'}), (pn {name: 'Peter'})
    SET at = properties(pn)
    RETURN at, pn
$$) AS (at agtype, pn agtype);

SELECT * FROM cypher('cypher_set_1', $$
    MATCH (at {name: 'Kevin'}), (pn {name: 'Matt'})
    SET at = pn
    RETURN at, pn
$$) AS (at agtype, pn agtype);

-- test replacing all properties using a map and =
SELECT * FROM cypher('cypher_set_1', $$
    MATCH (m {name: 'Matt'})
    SET m = {name: 'Peter Smith', position: 'Entrepreneur', city:NULL}
    RETURN m
$$) AS (m agtype);

-- test removing all properties using an empty map and =
SELECT * FROM cypher('cypher_set_1', $$
    MATCH (p {name: 'Juan'})
    SET p = {}
    RETURN p
$$) AS (p agtype);

-- test assigning non-map to an entity
SELECT * FROM cypher('cypher_set_1', $$
    MATCH (p {name: 'Peter'})
    SET p = "Peter"
    RETURN p
$$) AS (p agtype);

SELECT * FROM cypher('cypher_set_1', $$
    MATCH (p {name: 'Peter'})
    SET p = sqrt(4)
    RETURN p
$$) AS (p agtype);

-- test plus-equal
-- expected: {name:'Rob', age:47, city:London}
SELECT * FROM cypher('cypher_set_1', $$
    MATCH (p {name: 'Robert'})
    SET p += {name:'Rob', role:NULL, age:47}
    RETURN p
$$) AS (p agtype);

-- expected: no change
SELECT * FROM cypher('cypher_set_1', $$
    MATCH (p {name: 'Rob'})
    SET p += {}
    RETURN p
$$) AS (p agtype);

-- test plus-equal with original properties having non-scalar values
SELECT * FROM cypher('cypher_set_1', $$
    MATCH (p {map: {}})
    SET p += {json: {a: -1, b: ['a', -1, true], c: {d: 'string'}}}
    RETURN p
$$) AS (p agtype);

SELECT * FROM cypher('cypher_set_1', $$
    MATCH (p: VertexA {map: {}})
    SET p += {list_upd: [1, 2, 3, 4, 5]}
    RETURN p
$$) AS (p agtype);

SELECT * FROM cypher('cypher_set_1', $$
    MATCH (p: VertexA)
    SET p += {vertex: {id: 281474976710659, label: "", properties: {a: 1, b: [1, 2, 3]}}::vertex}
    RETURN p
$$) AS (p agtype);

SELECT * FROM cypher('cypher_set_1', $$
    MATCH (p {map: {}})
    SET p += {}
    RETURN p
$$) AS (p agtype);

--
-- Check passing mismatched types with SET
-- Issue 899
--
SELECT * FROM cypher('cypher_set_1', $$
    CREATE (x) SET x.n0 = (true OR true) RETURN x
$$) AS (p agtype);

SELECT * FROM cypher('cypher_set_1', $$
    CREATE (x) SET x.n0 = (true OR false), x.n1 = (false AND false), x.n2 = (false = false) RETURN x
$$) AS (p agtype);

--
-- Issue 1634: Setting all properties with map object causes error
--
SELECT * FROM create_graph('issue_1634');

-- this did not work and was fixed
SELECT * FROM cypher('issue_1634', $$ WITH {first: 'jon', last: 'snow'} AS map
                                      MERGE (v:PERSION {id: '1'})
                                      SET v=map
                                      RETURN v,map $$) as (v agtype, map agtype);

-- these 2 did work and are added as extra tests
SELECT * FROM cypher('issue_1634', $$ MATCH (u) DELETE (u) $$) AS (u agtype);
SELECT * FROM cypher('issue_1634', $$ WITH {first: 'jon', last: 'snow'} AS map
                                      MERGE (v:PERSION {id: '1'})
                                      SET v.first=map.first, v.last=map.last
                                      RETURN v,map $$) as (v agtype, map agtype);

SELECT * FROM cypher('issue_1634', $$ MATCH (u) DELETE (u) $$) AS (u agtype);
SELECT * FROM cypher('issue_1634', $$ MERGE (v:PERSION {id: '1'})
                                      SET v={first: 'jon', last: 'snow'}
                                      RETURN v $$) as (v agtype);

SELECT * FROM cypher('issue_1634', $$ MATCH (u) DELETE (u) $$) AS (u agtype);

--
-- Issue 1884: column reference is ambiguous when using same variable in
--             SET expression and RETURN clause
--
-- These tests cover:
-- 1. "column reference is ambiguous" error when variable is used in both
--    SET expression RHS (e.g., SET n.prop = n) and RETURN clause
-- 2. "Invalid AGT header value" error caused by incorrect offset calculation
--    when nested VERTEX/EDGE/PATH values are serialized in properties
--
-- Tests use isolated data to keep output manageable and avoid cumulative nesting
--
SELECT * FROM create_graph('issue_1884');

-- ============================================================================
-- Test Group A: Basic "column reference is ambiguous" fix (Issue 1884)
-- ============================================================================

-- Test A1: Core issue - SET n.prop = n with RETURN n (the original bug)
SELECT * FROM cypher('issue_1884', $$
    CREATE (n:TestA1 {name: 'A1'})
    SET n.self = n
    RETURN n
$$) AS (result agtype);

-- Test A2: Multiple variables in SET and RETURN
SELECT * FROM cypher('issue_1884', $$
    CREATE (a:TestA2 {name: 'A'})-[e:LINK {w: 1}]->(b:TestA2 {name: 'B'})
    SET a.edge = e, b.edge = e
    RETURN a, e, b
$$) AS (a agtype, e agtype, b agtype);

-- Test A3: SET edge property to node reference
SELECT * FROM cypher('issue_1884', $$
    CREATE (a:TestA3 {name: 'X'})-[e:REL]->(b:TestA3 {name: 'Y'})
    SET e.src = a, e.dst = b
    RETURN e
$$) AS (e agtype);

-- ============================================================================
-- Test Group B: Nested VERTEX/EDGE/PATH serialization (offset error fix)
-- ============================================================================

-- Test B1: Vertex nested in vertex property (tests VERTEX serialization)
SELECT * FROM cypher('issue_1884', $$
    CREATE (n:TestB1 {val: 1})
    SET n.copy = n
    RETURN n
$$) AS (result agtype);

-- Verify nested vertex can be read back
SELECT * FROM cypher('issue_1884', $$
    MATCH (n:TestB1)
    RETURN n.copy
$$) AS (copy agtype);

-- Test B2: Edge nested in node property (tests EDGE serialization)
SELECT * FROM cypher('issue_1884', $$
    CREATE (a:TestB2 {name: 'start'})-[e:B2REL {x: 100}]->(b:TestB2 {name: 'end'})
    SET a.myEdge = e
    RETURN a
$$) AS (a agtype);

-- Verify nested edge can be read back
SELECT * FROM cypher('issue_1884', $$
    MATCH (n:TestB2 {name: 'start'})
    RETURN n.myEdge
$$) AS (edge agtype);

-- Test B3: Path nested in node property (tests PATH serialization)
-- First create the pattern
SELECT * FROM cypher('issue_1884', $$
    CREATE (a:TestB3)-[e:B3REL]->(b:TestB3)
    RETURN a
$$) AS (a agtype);

-- Then match the path and set it (MATCH only sees committed data)
SELECT * FROM cypher('issue_1884', $$
    MATCH p = (a:TestB3)-[e:B3REL]->(b:TestB3)
    SET a.myPath = p
    RETURN a
$$) AS (a agtype);

-- Verify nested path can be read back
SELECT * FROM cypher('issue_1884', $$
    MATCH (n:TestB3)
    WHERE n.myPath IS NOT NULL
    RETURN n.myPath
$$) AS (path agtype);

-- ============================================================================
-- Test Group C: Nested structures in arrays and maps
-- ============================================================================

-- Test C1: Vertex in array
SELECT * FROM cypher('issue_1884', $$
    CREATE (n:TestC1 {tag: 'arrtest'})
    SET n.arr = [n]
    RETURN n
$$) AS (result agtype);

-- Verify array with nested vertex
SELECT * FROM cypher('issue_1884', $$
    MATCH (n:TestC1)
    RETURN n.arr[0]
$$) AS (elem agtype);

-- Test C2: Vertex in map
SELECT * FROM cypher('issue_1884', $$
    CREATE (n:TestC2 {tag: 'maptest'})
    SET n.obj = {node: n}
    RETURN n
$$) AS (result agtype);

-- Verify map with nested vertex
SELECT * FROM cypher('issue_1884', $$
    MATCH (n:TestC2)
    RETURN n.obj.node
$$) AS (node agtype);

-- ============================================================================
-- Test Group D: MERGE and CREATE with self-reference
-- ============================================================================

-- Test D1: MERGE with SET self-reference
SELECT * FROM cypher('issue_1884', $$
    MERGE (n:TestD1 {name: 'merged'})
    SET n.ref = n
    RETURN n
$$) AS (result agtype);

-- Test D2: CREATE with SET self-reference
SELECT * FROM cypher('issue_1884', $$
    CREATE (n:TestD2 {name: 'created'})
    SET n.ref = n
    RETURN n
$$) AS (result agtype);

-- ============================================================================
-- Test Group E: Functions with variable references
-- ============================================================================

-- Test E1: id() and label() functions
SELECT * FROM cypher('issue_1884', $$
    CREATE (n:TestE1 {name: 'functest'})
    SET n.myId = id(n), n.myLabel = label(n)
    RETURN n
$$) AS (result agtype);

-- Test E2: nodes() and relationships() with path
-- First create the pattern
SELECT * FROM cypher('issue_1884', $$
    CREATE (a:TestE2)-[e:E2REL]->(b:TestE2)
    RETURN a
$$) AS (a agtype);

-- Then match the path and extract nodes/relationships (MATCH only sees committed data)
SELECT * FROM cypher('issue_1884', $$
    MATCH p = (a:TestE2)-[e:E2REL]->(b:TestE2)
    SET a.pathNodes = nodes(p), a.pathRels = relationships(p)
    RETURN a
$$) AS (a agtype);

--
-- Issue 2493: a clause that reads must see every update a preceding SET
-- made, not only the updates from that clause's first input row.
--
SELECT create_graph('issue_2493_set');

SELECT * FROM cypher('issue_2493_set', $$
    UNWIND [1, 2, 3] AS i CREATE (:x {id: i})
$$) as (a agtype);

-- all three updates must be visible to the later MATCH
SELECT * FROM cypher('issue_2493_set', $$
    MATCH (n:x) SET n.marked = true
    WITH count(*) AS ignored
    MATCH (m:x) WHERE m.marked = true
    RETURN count(m)
$$) as (visible agtype);

-- the same for REMOVE, which shares the SET executor
SELECT * FROM cypher('issue_2493_set', $$
    MATCH (n:x) REMOVE n.marked
    WITH count(*) AS ignored
    MATCH (m:x) WHERE m.marked = true
    RETURN count(m)
$$) as (still_marked agtype);

-- updates written earlier drive a later CREATE
SELECT * FROM cypher('issue_2493_set', $$
    MATCH (n:x) SET n.ready = true
    WITH count(*) AS ignored
    MATCH (m:x) WHERE m.ready = true
    CREATE (:derived {from: m.id})
$$) as (a agtype);

SELECT * FROM cypher('issue_2493_set', $$
    MATCH (d:derived) RETURN count(d)
$$) as (derived agtype);

-- a SET must still not see its own writes: this updates each vertex once
SELECT * FROM cypher('issue_2493_set', $$
    MATCH (n:x) SET n.pass = 1 RETURN count(*)
$$) as (updated agtype);

SELECT * FROM cypher('issue_2493_set', $$
    MATCH (m:x) WHERE m.pass = 1 RETURN count(m)
$$) as (persisted agtype);

SELECT drop_graph('issue_2493_set', true);

--
-- Issue 2629: a second SET of the same vertex or edge in one statement was
-- silently dropped
--
SELECT create_graph('issue_2629');

-- a terminal SET reaching the same vertex from several input rows
SELECT * FROM cypher('issue_2629', $$ CREATE (:A {id: 1}) $$) AS (a agtype);
SELECT * FROM cypher('issue_2629', $$
    UNWIND [3, 4] AS v MATCH (n:A {id: 1}) SET n.d = v
$$) AS (a agtype);
SELECT * FROM cypher('issue_2629', $$
    MATCH (n:A {id: 1}) RETURN n.d
$$) AS (d agtype);

-- SET after MERGE ... ON CREATE SET
SELECT * FROM cypher('issue_2629', $$
    MERGE (n:C {id: 1}) ON CREATE SET n.f = 1 SET n.d = 2
$$) AS (a agtype);
SELECT * FROM cypher('issue_2629', $$
    MATCH (n:C {id: 1}) RETURN n.f, n.d
$$) AS (f agtype, d agtype);

-- SET after MERGE ... ON MATCH SET
SELECT * FROM cypher('issue_2629', $$ CREATE (:D {id: 1, c: 5}) $$) AS (a agtype);
SELECT * FROM cypher('issue_2629', $$
    MERGE (n:D {id: 1}) ON MATCH SET n.c = 7 SET n.d = 1 RETURN n.c, n.d
$$) AS (c agtype, d agtype);
SELECT * FROM cypher('issue_2629', $$
    MATCH (n:D {id: 1}) RETURN n.c, n.d
$$) AS (c agtype, d agtype);

-- the same on an edge
SELECT * FROM cypher('issue_2629', $$ CREATE (:E {id: 1}), (:E {id: 2}) $$) AS (a agtype);
SELECT * FROM cypher('issue_2629', $$
    MATCH (a:E {id: 1}), (b:E {id: 2})
    MERGE (a)-[r:R]->(b) ON CREATE SET r.f = 1 SET r.c = 2
$$) AS (a agtype);
SELECT * FROM cypher('issue_2629', $$
    MATCH (:E)-[r:R]->(:E) RETURN r.f, r.c
$$) AS (f agtype, c agtype);

-- the same vertex through two variables: both properties are kept
SELECT * FROM cypher('issue_2629', $$ CREATE (:K {id: 1}) $$) AS (a agtype);
SELECT * FROM cypher('issue_2629', $$
    MATCH (n:K {id: 1}), (m:K {id: 1}) SET n.a = 1, m.b = 2
$$) AS (a agtype);
SELECT * FROM cypher('issue_2629', $$
    MATCH (n:K {id: 1}) RETURN n.a, n.b
$$) AS (a agtype, b agtype);

-- a vertex that is the start of one row and the end of another
SELECT * FROM cypher('issue_2629', $$
    CREATE (:P {id: 1})-[:T]->(:P {id: 2})-[:T]->(:P {id: 3})
$$) AS (a agtype);
SELECT * FROM cypher('issue_2629', $$
    MATCH (a:P)-[:T]->(b:P) SET a.src = 1, b.dst = 1
$$) AS (a agtype);
SELECT * FROM cypher('issue_2629', $$
    MATCH (n:P) RETURN n.id, n.src, n.dst ORDER BY n.id
$$) AS (id agtype, src agtype, dst agtype);

-- REMOVE and += on a vertex already updated by the statement
SELECT * FROM cypher('issue_2629', $$ CREATE (:Q {id: 1, a: 1}) $$) AS (a agtype);
SELECT * FROM cypher('issue_2629', $$
    UNWIND [1, 2] AS v MATCH (n:Q {id: 1}) SET n += {b: v} REMOVE n.a
$$) AS (a agtype);
SELECT * FROM cypher('issue_2629', $$
    MATCH (n:Q {id: 1}) RETURN properties(n)
$$) AS (p agtype);

SELECT drop_graph('issue_2629', true);

--
-- Clean up
--
DROP TABLE tbl;
DROP FUNCTION set_test;
SELECT drop_graph('cypher_set', true);
SELECT drop_graph('cypher_set_1', true);
SELECT drop_graph('issue_1634', true);
SELECT drop_graph('issue_1884', true);

--
-- End
--
