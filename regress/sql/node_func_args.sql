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

--
-- age_startnode() / age_endnode() take the graph name as a hidden first
-- argument. Calling them directly from SQL with a non-string graph name used
-- to crash the backend (the argument was only checked with Assert()).
--
SELECT create_graph('node_func_args');
SELECT * FROM cypher('node_func_args', $$
    CREATE (:A {i: 1})-[:R]->(:B {i: 2})
$$) AS (r agtype);

-- normal usage through Cypher must still work
SELECT * FROM cypher('node_func_args', $$
    MATCH ()-[e:R]->() RETURN startNode(e), endNode(e)
$$) AS (s agtype, e agtype);

-- NULL edge returns NULL
SELECT age_startnode('"node_func_args"'::agtype, NULL::agtype);
SELECT age_endnode('"node_func_args"'::agtype, NULL::agtype);

-- invalid graph name arguments must raise errors, not crash
SELECT age_startnode('1'::agtype, '2'::agtype);
SELECT age_endnode('1'::agtype, '2'::agtype);
SELECT age_endnode(age_timestamp()::agtype, age_e()::agtype);
SELECT age_startnode('3.14'::agtype, '2'::agtype);
SELECT age_endnode('true'::agtype, '2'::agtype);
SELECT age_endnode('[1, 2]'::agtype, '2'::agtype);
SELECT age_endnode('{"a": 1}'::agtype, '2'::agtype);
SELECT age_endnode('null'::agtype, '2'::agtype);
SELECT age_startnode(NULL::agtype, '2'::agtype);
SELECT age_endnode(NULL::agtype, '2'::agtype);

-- the original reproducer
SELECT ref_0.relation AS c0
FROM ag_catalog.ag_label AS ref_0
WHERE age_endnode(age_timestamp()::agtype, age_e()::agtype) IS NOT NULL
ORDER BY c0;

-- cleanup
SELECT drop_graph('node_func_args', true);
