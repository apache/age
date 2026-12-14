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

#include "postgres.h"

#include "executor/executor.h"
#include "nodes/makefuncs.h"
#include "utils/datum.h"
#include "utils/rls.h"

#include "catalog/ag_label.h"
#include "executor/cypher_executor.h"
#include "executor/cypher_utils.h"
#include "utils/age_global_graph.h"
#include "utils/agtype.h"

/*
 * The following structure is used to hold a single vertex or edge component
 * of a path. The smallest path is just a single vertex.
 *
 * Note: This structure is only useful for paths when stored in a dynamic
 *       array.
 *
 * Note: id, start_id and end_id hold graphid values, never Datums. They are
 *       converted with GRAPHID_GET_DATUM/DATUM_GET_GRAPHID where they meet a
 *       Datum. On a 64-bit build the two are the same bits, but with
 *       SIZEOF_DATUM=4 a graphid Datum is a pointer, and storing it here (or
 *       reading a graphid stored here as a Datum) writes edges with
 *       start_id/end_id from whatever that address holds.
 */
typedef struct path_entry
{
    bool actual;                /* actual tuple passed in for a vertex */
    cypher_rel_dir direction;   /* the direction for the edge */
    graphid id;                 /* id of the vertex or edge */
    bool id_isNull;             /* id isNull */
    graphid start_id;           /* edge start id */
    graphid end_id;             /* edge end id */
    Oid label;                  /* label oid */
    Datum prop;                 /* properties datum */
    bool prop_isNull;           /* properties isNull */
    Datum final_prop;           /* properties after ON CREATE SET */
    bool final_prop_isNull;
    bool has_final_prop;
    uint32 dih;                 /* datum_image_hash of properties datum */
} path_entry;

/*
 * The following structure is used to hold a path_entry in a linked list.
 *
 * Note: The path_entry is stored as a pointer to a pointer. In this case
 *       the **path_entry is a dynamic array of path_entry elements.
 */
typedef struct created_path
{
    struct created_path *next;  /* next link in linked list of path_entrys */
    struct path_entry **entry;  /* path_entry array for this link */
} created_path;

/*
 * An entity created by MERGE whose insert is deferred until ON CREATE SET
 * has been applied to its properties in memory, so the inserted row
 * carries the final property map and table CHECK constraints, RLS insert
 * policies, generated columns and INSERT triggers see that final map
 * rather than the pattern properties alone (issue #2658).
 */
typedef struct pending_insert
{
    cypher_target_node *node;
    ResultRelInfo *resultRelInfo;
    TupleTableSlot *elemTupleSlot;
    Datum id;
    Datum start_id;
    Datum end_id;
    Datum prop;
    bool prop_isNull;
    int path_index;
} pending_insert;

static void begin_cypher_merge(CustomScanState *node, EState *estate,
                               int eflags);
static TupleTableSlot *exec_cypher_merge(CustomScanState *node);
static void end_cypher_merge(CustomScanState *node);
static void rescan_cypher_merge(CustomScanState *node);
static Datum merge_vertex(cypher_merge_custom_scan_state *css,
                          cypher_target_node *node, ListCell *next, List* list,
                          path_entry **path_array, int path_index,
                          bool should_insert);
static void merge_edge(cypher_merge_custom_scan_state *css,
                       cypher_target_node *node, Datum prev_vertex_id,
                       ListCell *next, List *list,
                       path_entry **path_array, int path_index,
                       bool should_insert);
static void process_simple_merge(CustomScanState *node);
static bool check_path(cypher_merge_custom_scan_state *css,
                       TupleTableSlot *slot);
static void process_path(cypher_merge_custom_scan_state *css,
                         path_entry **path_array, bool should_insert);
static void mark_tts_isnull(TupleTableSlot *slot);
static void mark_scan_slot_valid(TupleTableSlot *slot);

/* Convert a properties map datum to an agtype_value object. */
static agtype_value *properties_datum_to_value(Datum prop)
{
    agtype *prop_agtype = DATUM_GET_AGTYPE_P(prop);
    agtype_iterator *it = agtype_iterator_init(&prop_agtype->root);
    agtype_parse_state *parse_state = NULL;
    agtype_value *value = NULL;
    agtype_iterator_token tok;

    do
    {
        agtype_value *elem = palloc0(sizeof(agtype_value));

        tok = agtype_iterator_next(&it, elem, true);
        value = push_agtype_value(&parse_state, tok,
                                  tok < WAGT_BEGIN_ARRAY ? elem : NULL);
    } while (tok != WAGT_DONE && tok != WAGT_END_OBJECT);

    return value;
}

static void queue_pending_insert(cypher_merge_custom_scan_state *css,
                                 cypher_target_node *node,
                                 ResultRelInfo *resultRelInfo,
                                 TupleTableSlot *elemTupleSlot, Datum id,
                                 Datum start_id, Datum end_id, Datum prop,
                                 bool prop_isNull, int path_index);
static void apply_on_create_before_insert(cypher_merge_custom_scan_state *css,
                                          path_entry **path_array);

const CustomExecMethods cypher_merge_exec_methods = {MERGE_SCAN_STATE_NAME,
                                                     begin_cypher_merge,
                                                     exec_cypher_merge,
                                                     end_cypher_merge,
                                                     rescan_cypher_merge,
                                                     NULL, NULL, NULL, NULL,
                                                     NULL, NULL, NULL, NULL};

static path_entry **prebuild_path(CustomScanState *node);
static bool compare_2_paths(path_entry **lhs, path_entry **rhs,
                            int path_length);
static path_entry **find_duplicate_path(CustomScanState *node,
                                        path_entry **path_array);
static void free_path_entry_array(path_entry **path_array, int length);
static void preserve_path_properties(path_entry **path_array, int length,
                                     MemoryContext memory_context);

/*
 * Initializes the MERGE Execution Node at the beginning of the execution
 * phase.
 */
static void begin_cypher_merge(CustomScanState *node, EState *estate,
                               int eflags)
{
    cypher_merge_custom_scan_state *css =
        (cypher_merge_custom_scan_state *)node;
    ListCell *lc = NULL;
    Plan *subplan = NULL;
    css->created_paths_list = NULL;

    Assert(list_length(css->cs->custom_plans) == 1);

    /* initialize the subplan */
    subplan = linitial(css->cs->custom_plans);
    node->ss.ps.lefttree = ExecInitNode(subplan, estate, eflags);

    /* TODO is this necessary? Removing it seems to not have an impact */
    ExecAssignExprContext(estate, &node->ss.ps);

    ExecInitScanTupleSlot(estate, &node->ss,
                          ExecGetResultType(node->ss.ps.lefttree),
                          &TTSOpsVirtual);

    /*
     * When MERGE is not the last clause in a cypher query. Setup projection
     * information to pass to the parent execution node.
     */
    if (!CYPHER_CLAUSE_IS_TERMINAL(css->flags))
    {
        TupleDesc tupdesc = node->ss.ss_ScanTupleSlot->tts_tupleDescriptor;

        ExecAssignProjectionInfo(&node->ss.ps, tupdesc);
    }

    /*
     * For each vertex and edge in the path, setup the information
     * needed if we need to create them.
     */
    foreach(lc, css->path->target_nodes)
    {
        cypher_target_node *cypher_node =
            (cypher_target_node *)lfirst(lc);
        Relation rel = NULL;

        /*
         * This entity is references an entity that is already declared. Either
         * by a previous clause or an entity earlier in the MERGE path. In both
         * cases, this target_entry will not create data, only reference data
         * that already exists.
         */
        if (!CYPHER_TARGET_NODE_INSERT_ENTITY(cypher_node->flags))
        {
            continue;
        }

        /* Open relation and acquire a row exclusive lock. */
        rel = table_open(cypher_node->relid, RowExclusiveLock);

        /* Initialize resultRelInfo for the vertex */
        cypher_node->resultRelInfo = makeNode(ResultRelInfo);
        InitResultRelInfo(cypher_node->resultRelInfo, rel,
                          list_length(estate->es_range_table), NULL,
                          estate->es_instrument);

        /* Open all indexes for the relation */
        ExecOpenIndices(cypher_node->resultRelInfo, false);

        /* Setup the relation's tuple slot */
        cypher_node->elemTupleSlot = ExecInitExtraTupleSlot(
            estate,
            RelationGetDescr(cypher_node->resultRelInfo->ri_RelationDesc),
            &TTSOpsHeapTuple);

        if (cypher_node->id_expr != NULL)
        {
            cypher_node->id_expr_state =
                ExecInitExpr(cypher_node->id_expr, (PlanState *)node);
        }

        if (cypher_node->prop_expr != NULL)
        {
            cypher_node->prop_expr_state = ExecInitExpr(cypher_node->prop_expr,
                                                        (PlanState *)node);
        }

        /* Setup RLS WITH CHECK policies if RLS is enabled */
        if (check_enable_rls(rel->rd_id, InvalidOid, true) == RLS_ENABLED)
        {
            setup_wcos(cypher_node->resultRelInfo, estate, node, CMD_INSERT);
        }
    }

    /*
     * Pre-initialize ExprStates for ON CREATE SET / ON MATCH SET items.
     * This must happen once at plan init time, not per-row.
     */
    if (css->on_create_set_info != NULL)
    {
        foreach(lc, css->on_create_set_info->set_items)
        {
            cypher_update_item *item = (cypher_update_item *)lfirst(lc);
            if (item->prop_expr != NULL)
            {
                item->prop_expr_state = ExecInitExpr(
                    (Expr *)item->prop_expr, (PlanState *)node);
            }
        }
    }
    if (css->on_match_set_info != NULL)
    {
        foreach(lc, css->on_match_set_info->set_items)
        {
            cypher_update_item *item = (cypher_update_item *)lfirst(lc);
            if (item->prop_expr != NULL)
            {
                item->prop_expr_state = ExecInitExpr(
                    (Expr *)item->prop_expr, (PlanState *)node);
            }
        }
    }

    /*
     * Postgres does not assign the es_output_cid in queries that do
     * not write to disk, ie: SELECT commands. We need the command id
     * for our clauses, and we may need to initialize it. We cannot use
     * GetCurrentCommandId because there may be other cypher clauses
     * that have modified the command id.
     */
    if (estate->es_output_cid == 0)
    {
        estate->es_output_cid = estate->es_snapshot->curcid;
    }

    /* store the currentCommandId for this instance */
    css->base_currentCommandId = GetCurrentCommandId(false);

    Increment_Estate_CommandId(estate);
}

/*
 * Checks the subtree to see if the lateral join representing the MERGE path
 * found results. Returns true if the path does not exist and must be created,
 * false otherwise.
 */
static bool check_path(cypher_merge_custom_scan_state *css,
                       TupleTableSlot *slot)
{
    cypher_create_path *path = css->path;
    ListCell *lc = NULL;

    foreach(lc, path->target_nodes)
    {
        cypher_target_node *node = lfirst(lc);

        /*
         * If target_node as a valid attribute number and is a node not
         * declared in a previous clause, check the tuple position in the
         * slot. If the slot is null, the path was not found. The rules
         * state that if one part of the path does not exists, the whole
         * path must be created.
         */
        if (node->tuple_position != InvalidAttrNumber ||
            ((node->flags & CYPHER_TARGET_NODE_MERGE_EXISTS) == 0))
        {
            /*
             * Attribute number is 1 indexed and tts_values is 0 indexed,
             * offset by 1.
             */
            if (slot->tts_isnull[node->tuple_position - 1])
            {

                return true;
            }
        }
    }
    return false;
}

static void queue_pending_insert(cypher_merge_custom_scan_state *css,
                                 cypher_target_node *node,
                                 ResultRelInfo *resultRelInfo,
                                 TupleTableSlot *elemTupleSlot, Datum id,
                                 Datum start_id, Datum end_id, Datum prop,
                                 bool prop_isNull, int path_index)
{
    pending_insert *pending = palloc0(sizeof(pending_insert));

    pending->node = node;
    pending->resultRelInfo = resultRelInfo;
    pending->elemTupleSlot = elemTupleSlot;
    pending->id = id;
    pending->start_id = start_id;
    pending->end_id = end_id;
    pending->prop = prop;
    pending->prop_isNull = prop_isNull;
    pending->path_index = path_index;

    css->pending_inserts = lappend(css->pending_inserts, pending);
}

/*
 * Apply ON CREATE SET items in written order, in memory, then insert the
 * entities this MERGE created with their final property maps. Items on
 * entities that were not created here (bound variables) are also applied
 * in memory in order, so later items read earlier results whichever
 * entity they target, and written back with one update per entity after
 * the inserts.
 *
 * This makes MERGE ... ON CREATE SET atomic at the row level: a created
 * row is inserted once, with the properties the ON CREATE SET items
 * produce, so a CHECK constraint satisfied by the final map is not failed
 * by the intermediate pattern-only map (issue #2658). INSERT triggers see
 * the final map and no UPDATE trigger fires for the created entities.
 */
static void apply_on_create_before_insert(cypher_merge_custom_scan_state *css,
                                          path_entry **path_array)
{
    EState *estate = css->css.ss.ps.state;
    ExprContext *econtext = css->css.ss.ps.ps_ExprContext;
    TupleTableSlot *scanTupleSlot = econtext->ecxt_scantuple;
    List *bound_items = NIL;
    ListCell *lc;
    MemoryContext old_context;

    css->defer_inserts = false;
    css->on_create_handled = true;

    /*
     * The scan slot may not have been marked valid yet on the paths where
     * MERGE starts the query; expression evaluation needs it valid.
     */
    mark_scan_slot_valid(scanTupleSlot);

    /* Per-row scratch, as in apply_update_list. */
    old_context = MemoryContextSwitchTo(econtext->ecxt_per_tuple_memory);

    foreach (lc, css->on_create_set_info->set_items)
    {
        cypher_update_item *item = (cypher_update_item *)lfirst(lc);
        pending_insert *pending = NULL;
        ListCell *lc2;
        agtype_value *original_properties;
        agtype_value *altered_properties;
        Datum entity;
        Datum entity_id;
        Datum start_id = (Datum) 0;
        Datum end_id = (Datum) 0;
        char *label_name;
        bool is_vertex;

        foreach (lc2, css->pending_inserts)
        {
            pending_insert *candidate = (pending_insert *)lfirst(lc2);

            if (candidate->node->tuple_position == item->entity_position)
            {
                pending = candidate;
                break;
            }
        }

        if (pending != NULL)
        {
            if (pending->prop_isNull)
            {
                original_properties = palloc0(sizeof(agtype_value));
                original_properties->type = AGTV_OBJECT;
            }
            else
            {
                original_properties =
                    properties_datum_to_value(pending->prop);
            }
            entity_id = pending->id;
            start_id = pending->start_id;
            end_id = pending->end_id;
            label_name = pending->node->label_name;
            is_vertex = pending->node->type == LABEL_KIND_VERTEX;
        }
        else
        {
            agtype *original_entity;
            agtype_value *original_entity_value;
            agtype_value *id_value;
            agtype_value *label_value;

            /* Bound entity: read its current datum from the scan slot. */
            if (item->entity_position < 1 ||
                item->entity_position >
                    scanTupleSlot->tts_tupleDescriptor->natts ||
                scanTupleSlot->tts_isnull[item->entity_position - 1])
            {
                continue;
            }

            original_entity = DATUM_GET_AGTYPE_P(
                scanTupleSlot->tts_values[item->entity_position - 1]);
            original_entity_value = get_ith_agtype_value_from_container(
                &original_entity->root, 0);
            if (original_entity_value->type != AGTV_VERTEX &&
                original_entity_value->type != AGTV_EDGE)
            {
                ereport(ERROR,
                        (errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
                         errmsg("age %s clause can only update vertex and edges",
                                css->on_create_set_info->clause_name)));
            }

            id_value = GET_AGTYPE_VALUE_OBJECT_VALUE(original_entity_value,
                                                     "id");
            label_value = GET_AGTYPE_VALUE_OBJECT_VALUE(
                original_entity_value, "label");
            original_properties = GET_AGTYPE_VALUE_OBJECT_VALUE(
                original_entity_value, "properties");
            entity_id = GRAPHID_GET_DATUM(id_value->val.int_value);
            label_name = pnstrdup(label_value->val.string.val,
                                  label_value->val.string.len);
            is_vertex = original_entity_value->type == AGTV_VERTEX;
            if (!is_vertex)
            {
                agtype_value *start_value = GET_AGTYPE_VALUE_OBJECT_VALUE(
                    original_entity_value, "start_id");
                agtype_value *end_value = GET_AGTYPE_VALUE_OBJECT_VALUE(
                    original_entity_value, "end_id");

                start_id = GRAPHID_GET_DATUM(start_value->val.int_value);
                end_id = GRAPHID_GET_DATUM(end_value->val.int_value);
            }
        }

        altered_properties = cypher_set_altered_properties(
            &css->css, item, original_properties);

        if (pending != NULL)
        {
            pending->prop = AGTYPE_P_GET_DATUM(
                agtype_value_to_agtype(altered_properties));
            pending->prop_isNull = false;
        }
        else
        {
            /*
             * Queue one write-back per bound entity carrying the map as
             * computed at this point in the item order. Recomputing at
             * write time would read values later items changed.
             */
            cypher_update_item *bound_item = NULL;

            foreach (lc2, bound_items)
            {
                cypher_update_item *candidate =
                    (cypher_update_item *)lfirst(lc2);

                if (candidate->entity_position == item->entity_position)
                {
                    bound_item = candidate;
                    break;
                }
            }

            if (bound_item == NULL)
            {
                bound_item = palloc0(sizeof(cypher_update_item));
                bound_item->entity_position = item->entity_position;
                bound_item->var_name = item->var_name;
                bound_items = lappend(bound_items, bound_item);
            }
            bound_item->prop_name = NULL;
            bound_item->is_add = false;
            bound_item->remove_item = false;
            bound_item->prop_expr = (Node *)makeConst(
                AGTYPEOID, -1, InvalidOid, -1,
                AGTYPE_P_GET_DATUM(
                    agtype_value_to_agtype(altered_properties)),
                false, false);
            bound_item->prop_expr_state = NULL;
        }

        /* Refresh the entity datum the rest of the query will read. */
        if (is_vertex)
        {
            entity = make_vertex(entity_id, string_to_agtype(label_name),
                                 AGTYPE_P_GET_DATUM(agtype_value_to_agtype(
                                     altered_properties)));
        }
        else
        {
            entity = make_edge(entity_id, start_id, end_id,
                               string_to_agtype(label_name),
                               AGTYPE_P_GET_DATUM(agtype_value_to_agtype(
                                   altered_properties)));
        }

        if (item->entity_position >= 1 &&
            item->entity_position <=
                scanTupleSlot->tts_tupleDescriptor->natts)
        {
            scanTupleSlot->tts_values[item->entity_position - 1] = entity;
            scanTupleSlot->tts_isnull[item->entity_position - 1] = false;
        }

        /* Keep any path being built in step with the final properties. */
        foreach (lc2, css->path_values)
        {
            agtype *path_entity = (agtype *)lfirst(lc2);
            agtype_value *path_entity_value =
                get_ith_agtype_value_from_container(&path_entity->root, 0);
            agtype_value *path_id =
                GET_AGTYPE_VALUE_OBJECT_VALUE(path_entity_value, "id");

            if (path_id->val.int_value == DATUM_GET_GRAPHID(entity_id))
            {
                lfirst(lc2) = DatumGetPointer(entity);
            }
        }
    }

    /* Insert the created entities with their final property maps. */
    foreach (lc, css->pending_inserts)
    {
        pending_insert *pending = (pending_insert *)lfirst(lc);
        ResultRelInfo **old_result_relations = estate->es_result_relations;
        int prop_index = pending->node->type == LABEL_KIND_VERTEX ?
                         vertex_tuple_properties : edge_tuple_properties;

        pending->elemTupleSlot->tts_values[prop_index] = pending->prop;
        pending->elemTupleSlot->tts_isnull[prop_index] =
            pending->prop_isNull;

        estate->es_result_relations = &pending->resultRelInfo;

        if (css->base_currentCommandId == GetCurrentCommandId(false))
        {
            insert_entity_tuple(pending->resultRelInfo,
                                pending->elemTupleSlot, estate);
            CommandCounterIncrement();
        }
        else
        {
            insert_entity_tuple_cid(pending->resultRelInfo,
                                    pending->elemTupleSlot, estate,
                                    css->base_currentCommandId);
        }

        estate->es_result_relations = old_result_relations;

        /*
         * Remember the final map for a later input row that reuses this
         * created path, so ON MATCH SET starts from it rather than the
         * pattern properties. The pattern properties stay in place for
         * duplicate detection.
         */
        if (path_array != NULL && pending->path_index >= 0 &&
            path_array[pending->path_index] != NULL)
        {
            MemoryContext query_context =
                MemoryContextSwitchTo(estate->es_query_cxt);

            path_array[pending->path_index]->final_prop =
                pending->prop_isNull ? (Datum) 0 :
                datumCopy(pending->prop, false, -1);
            path_array[pending->path_index]->final_prop_isNull =
                pending->prop_isNull;
            path_array[pending->path_index]->has_final_prop = true;
            MemoryContextSwitchTo(query_context);
        }
    }
    css->pending_inserts = NIL;

    /* Write back bound entities updated above, one update each. */
    if (bound_items != NIL)
    {
        cypher_update_information bound_info = *css->on_create_set_info;

        bound_info.set_items = bound_items;
        apply_update_list(&css->css, &bound_info);
    }

    MemoryContextSwitchTo(old_context);
}

static void process_path(cypher_merge_custom_scan_state *css,
                         path_entry **path_array, bool should_insert)
{
    cypher_create_path *path = css->path;
    List *list = path->target_nodes;
    ListCell *lc = list_head(list);

    css->on_create_handled = false;

    /*
     * With ON CREATE SET, defer the inserts until the SET items have been
     * applied to the created entities in memory. Inserting first and
     * updating after would expose the intermediate pattern-only property
     * map to CHECK constraints, which are checked per row version and
     * cannot be deferred (issue #2658).
     */
    if (should_insert && css->on_create_set_info != NULL)
    {
        css->defer_inserts = true;
        css->pending_inserts = NIL;
    }

    /*
     * Create the first vertex. The create_vertex function will
     * create the rest of the path, if necessary.
     */
    merge_vertex(css, lfirst(lc), lnext(list, lc), list,
                 path_array, 0, should_insert);

    if (css->defer_inserts)
    {
        /*
         * Build the path datum first so ON CREATE SET items can read the
         * path variable; it is rebuilt below with the final properties.
         */
        if (path->path_attr_num != InvalidAttrNumber)
        {
            ExprContext *econtext = css->css.ss.ps.ps_ExprContext;
            TupleTableSlot *scantuple = econtext->ecxt_scantuple;
            int tuple_position = path->path_attr_num - 1;

            if (tuple_position >= 0 &&
                tuple_position < scantuple->tts_tupleDescriptor->natts)
            {
                scantuple->tts_values[tuple_position] =
                    make_path(css->path_values);
                scantuple->tts_isnull[tuple_position] = false;
            }
        }

        apply_on_create_before_insert(css, path_array);
    }

    /*
     * If this path is a variable, take the list that was accumulated
     * in the vertex/edge creation, create a path datum, and add to the
     * scantuple slot.
     */
    if (path->path_attr_num != InvalidAttrNumber)
    {
        ExprContext *econtext = css->css.ss.ps.ps_ExprContext;
        TupleTableSlot *scantuple = econtext->ecxt_scantuple;
        Datum result;
        int tuple_position = path->path_attr_num - 1;
        bool debug_flag = false;

        /*
         * We need to make sure that the tuple_position is within the
         * boundaries of the tuple's number of attributes. Otherwise, it
         * will corrupt memory. The cases where it doesn't fit within are
         * usually due to a variable that is specified but there isn't a RETURN
         * clause. In these cases we just don't bother to store the
         * value.
         */
         if (!debug_flag &&
             (tuple_position < scantuple->tts_tupleDescriptor->natts ||
              scantuple->tts_tupleDescriptor->natts != 1))
        {
            result = make_path(css->path_values);

            /* store the result */
            scantuple->tts_values[tuple_position] = result;
            scantuple->tts_isnull[tuple_position] = false;
        }
    }
}

/*
 * Function that handles the case where MERGE is the only clause in the query.
 */
static void process_simple_merge(CustomScanState *node)
{
    cypher_merge_custom_scan_state *css =
        (cypher_merge_custom_scan_state *)node;
    EState *estate = css->css.ss.ps.state;
    TupleTableSlot *slot = NULL;

    /*Process the subtree first */
    Decrement_Estate_CommandId(estate)
    slot = ExecProcNode(node->ss.ps.lefttree);
    Increment_Estate_CommandId(estate)

    if (TupIsNull(slot))
    {
        ExprContext *econtext = node->ss.ps.ps_ExprContext;
        SubqueryScanState *sss = (SubqueryScanState *)node->ss.ps.lefttree;

        /* our child execution node should be a subquery */
        Assert(IsA(sss, SubqueryScanState));

        /* setup the scantuple that the process_path needs */
        econtext->ecxt_scantuple = sss->ss.ss_ScanTupleSlot;
        mark_tts_isnull(econtext->ecxt_scantuple);

        process_path(css, NULL, true);

        /* ON CREATE SET: path was just created */
        if (css->on_create_set_info && !css->on_create_handled)
        {
            mark_scan_slot_valid(econtext->ecxt_scantuple);
            apply_update_list(&css->css, css->on_create_set_info);
        }
    }
    else
    {
        /* ON MATCH SET: path already exists */
        if (css->on_match_set_info)
        {
            ExprContext *econtext = node->ss.ps.ps_ExprContext;

            econtext->ecxt_scantuple =
                node->ss.ps.lefttree->ps_ProjInfo->pi_exprContext->ecxt_scantuple;

            apply_update_list(&css->css, css->on_match_set_info);
        }
    }
}

/*
 * mark_scan_slot_valid - mark a scan slot as populated after direct writes
 * to tts_values[] by process_path.
 *
 * This does the same bookkeeping as ExecStoreVirtualTuple (clear TTS_EMPTY,
 * set tts_nvalid = natts) but without the TTS_EMPTY precondition assertion.
 * We cannot use ExecStoreVirtualTuple here because process_path writes into
 * a scan slot that already holds the subquery's output tuple -- the slot is
 * NOT empty, and asserting it is would fire under --enable-cassert while
 * silently clearing the flag on release builds.
 */
static void mark_scan_slot_valid(TupleTableSlot *slot)
{
    slot->tts_flags &= ~TTS_FLAG_EMPTY;
    slot->tts_nvalid = slot->tts_tupleDescriptor->natts;
}

/*
 * Iterate through the TupleTableSlot's tts_values and marks the isnull field
 * with true.
 */
static void mark_tts_isnull(TupleTableSlot *slot)
{
    int numberOfAttributes = slot->tts_tupleDescriptor->natts;
    int i;

    for (i = 0; i < numberOfAttributes; i++)
    {
        Datum val;

        val = slot->tts_values[i];

        if (val == (Datum)NULL)
        {
            slot->tts_isnull[i] = true;
        }
    }
}

/* helper function to free a path_entry array given its length */
static void free_path_entry_array(path_entry **path_array, int length)
{
    int index;

    for (index = 0; index < length; index++)
    {
        pfree_if_not_null(path_array[index]);
    }

    /* free up the array container */
    pfree_if_not_null(path_array);
}

/*
 * Copy new-entity properties into created_paths_list's memory context.
 * prebuild_path() evaluates these Datums in the per-row expression context,
 * but created_paths_list is retained until node shutdown.
 */
static void preserve_path_properties(path_entry **path_array, int length,
                                     MemoryContext memory_context)
{
    MemoryContext old_context;
    int index;

    old_context = MemoryContextSwitchTo(memory_context);

    for (index = 0; index < length; index++)
    {
        path_entry *entry = path_array[index];

        if (!entry->actual && !entry->prop_isNull)
        {
            entry->prop = datumCopy(entry->prop, false, -1);
        }
    }

    MemoryContextSwitchTo(old_context);
}

/*
 * Helper function to prebuild a path. The user needs to free the returned
 * path_entry when done.
 *
 * Note: The prebuilt path and its components are not filled out completely by
 *       this function. merge_vertex and merge_edge will/should fill out the
 *       rest. This is because the ID fields autoincrement the next available ID
 *       when evaluated AND the generated prebuilt path might not be used.
 */
static path_entry **prebuild_path(CustomScanState *node)
{
    cypher_merge_custom_scan_state *css =
        (cypher_merge_custom_scan_state *)node;
    List *nodes = css->path->target_nodes;
    int path_length = list_length(nodes);
    ListCell *lc = NULL;
    ExprContext *econtext = css->css.ss.ps.ps_ExprContext;
    int counter = 0;

    path_entry **path_array = NULL;
    path_array = palloc0(sizeof(path_entry *) * path_length);

    /* iterate through the path, partially prebuilding it */
    foreach (lc, nodes)
    {
        /* get the node/edge and allocate the memory needed */
        cypher_target_node *node = lfirst(lc);
        path_entry *entry = palloc0(sizeof(path_entry));

        /* if this isn't an actual passed in tuple */
        if (CYPHER_TARGET_NODE_INSERT_ENTITY(node->flags))
        {
            bool isNull = false;

            entry->actual = false;
            entry->id = 0;
            entry->id_isNull = true;
            entry->direction = node->dir;
            entry->label = node->relid;
            entry->prop = ExecEvalExprSwitchContext(node->prop_expr_state,
                                                          econtext, &isNull);
            entry->prop_isNull = isNull;
            entry->dih = datum_image_hash(entry->prop, false, -1);
        }
        /* otherwise, it is */
        else
        {
            EState *estate = css->css.ss.ps.state;
            TupleTableSlot *scanTupleSlot = econtext->ecxt_scantuple;

            agtype *agt = NULL;
            Datum d;
            agtype_value *agtv_vertex = NULL;
            agtype_value *agtv_id = NULL;

            /* check that the variable isn't NULL */
            if (scanTupleSlot->tts_isnull[node->tuple_position - 1])
            {
                ereport(ERROR,
                        (errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
                         errmsg("Existing variable %s cannot be NULL in MERGE clause",
                                node->variable_name)));
            }

            /* get the vertex agtype in the scanTupleSlot */
            d = scanTupleSlot->tts_values[node->tuple_position - 1];
            agt = DATUM_GET_AGTYPE_P(d);

            /* Convert to an agtype value */
            agtv_vertex = get_ith_agtype_value_from_container(&agt->root, 0);

            if (agtv_vertex->type != AGTV_VERTEX)
            {
                ereport(ERROR,
                        (errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
                         errmsg("agtype must resolve to a vertex")));
            }

            /* extract the id agtype field */
            agtv_id = GET_AGTYPE_VALUE_OBJECT_VALUE(agtv_vertex, "id");

            /* set the necessary entry fields - actual & id */
            entry->actual = true;
            entry->id = (graphid) agtv_id->val.int_value;
            entry->id_isNull = false;
            entry->prop = 0;
            entry->prop_isNull = true;
            entry->dih = 0;

            if (!SAFE_TO_SKIP_EXISTENCE_CHECK(node->flags))
            {
                if (!entity_exists(estate, css->graph_oid, entry->id))
                {
                    ereport(ERROR,
                            (errcode(ERRCODE_OBJECT_NOT_IN_PREREQUISITE_STATE),
                             errmsg("vertex assigned to variable %s was deleted",
                                    node->variable_name)));
                }
            }
        }

        /* save the pointer and move to the next */
        path_array[counter++] = entry;
    }

    return path_array;
}

/*
 * Helper function to compare 2 paths. By definition, paths don't know
 * specifics, so this comparison is somewhat generic.
 */
static bool compare_2_paths(path_entry **lhs, path_entry **rhs, int path_length)
{
    int i;

    /* iterate through the entire path, returning false for any mismatch */
    for (i = 0; i < path_length; i++)
    {
        /* if these are actual vertices (passed in from a variable) */
        if (lhs[i]->actual == rhs[i]->actual &&
            lhs[i]->actual == true)
        {
            /* just check the IDs */
            if (lhs[i]->id != rhs[i]->id)
            {
                return false;
            }
            else
            {
                continue;
            }
        }

        /* are the labels the same */
        if (lhs[i]->label != rhs[i]->label)
        {
            return false;
        }

        /* are the directions the same */
        if (lhs[i]->direction != rhs[i]->direction)
        {
            return false;
        }

        /* are the properties datum hashes the same */
        if (lhs[i]->dih != rhs[i]->dih)
        {
            return false;
        }

        /* are the properties datum images the same */
        if (!datum_image_eq(lhs[i]->prop, rhs[i]->prop, false, -1))
        {
            return false;
        }
    }

    /* no mismatches so it must match */
    return true;
}

/* helper function to find a duplicate path in the created_paths_list */
static path_entry **find_duplicate_path(CustomScanState *node,
                                         path_entry **path_array)
{
    cypher_merge_custom_scan_state *css =
        (cypher_merge_custom_scan_state *)node;
    int path_length = list_length(css->path->target_nodes);

    /* if the list is NULL just return NULL */
    if (css->created_paths_list == NULL)
    {
        return NULL;
    }
    /* otherwise, check to see if the path already exists */
    else
    {
        /* set to the top of the list */
        created_path *curr_path = css->created_paths_list;

        /* iterate through our list of created paths */
        while (curr_path != NULL)
        {
            /* if we have found the entry, return it */
            if (compare_2_paths(path_array, curr_path->entry, path_length))
            {
                return curr_path->entry;
            }

            /* otherwise, get the next path */
            curr_path = curr_path->next;
        }
    }

    /* if we didn't find it, return NULL */
    return NULL;
}

/*
 * Function that is called mid-execution. This function will call
 * its subtree in the execution tree, and depending on the results
 * create the new path, and depending on the context of the MERGE
 * within the query pass data to the parent execution node.
 *
 * Returns a TupleTableSlot with the next tuple to it parent or
 * Returns NULL when MERGE has no more tuples to emit.
 */
static TupleTableSlot *exec_cypher_merge(CustomScanState *node)
{
    cypher_merge_custom_scan_state *css =
        (cypher_merge_custom_scan_state *)node;
    EState *estate = css->css.ss.ps.state;
    ExprContext *econtext = css->css.ss.ps.ps_ExprContext;
    TupleTableSlot *slot = NULL;
    bool terminal = CYPHER_CLAUSE_IS_TERMINAL(css->flags);

    /*
     * There are three cases that dictate the flow of the execution logic.
     *
     * 1. MERGE is not the first clause in the cypher query.
     * 2. MERGE is the first clause and there are no following clauses.
     * 3. MERGE is the first clause and there are following clauses.
     * CYPHER_CLAUSE_FLAG_PREVIOUS_CLAUSE
     */
    if (CYPHER_CLAUSE_HAS_PREVIOUS_CLAUSE(css->flags))
    {
        /*
         * Case 1: MERGE is not the first clause in the cypher query.
         *
         * For this case, we need to process all tuples given to us by the
         * previous clause. When we receive a tuple from the previous clause:
         * check to see if the left lateral join found the pattern already. If
         * it did, we don't need to create the pattern. If the lateral join did
         * not find the whole path, create the whole path.
         *
         * For non-terminal MERGE, we eagerly process ALL input rows before
         * returning any results. This ensures that all entities created by
         * this MERGE are committed to the database before any parent plan
         * node (such as another MERGE's lateral join) scans the tables.
         * Without eager processing, chained MERGEs cannot see each other's
         * changes because the parent's join scan is materialized before the
         * child MERGE finishes all its iterations.
         *
         * For terminal MERGE, all tuples are processed in a single pass
         * and NULL is returned.
         */

        /*
         * Non-terminal: eagerly process all rows and buffer the results.
         */
        if (!terminal && !css->eager_buffer_filled)
        {
            css->eager_tuples = NIL;
            css->eager_tuples_index = 0;

            while (true)
            {
                TupleTableSlot *projected;
                HeapTuple htup;

                /* Release scratch retained by the preceding input row. */
                ResetExprContext(econtext);
                ResetPerTupleExprContext(estate);

                /* Process the subtree first */
                Decrement_Estate_CommandId(estate)
                slot = ExecProcNode(node->ss.ps.lefttree);
                Increment_Estate_CommandId(estate)

                if (TupIsNull(slot))
                {
                    break;
                }

                /* setup the scantuple that the process_path needs */
                econtext->ecxt_scantuple =
                    node->ss.ps.lefttree->ps_ProjInfo->pi_exprContext->ecxt_scantuple;

                /*
                 * Check the subtree to see if the lateral join
                 * representing the MERGE path found results. If not,
                 * we need to create the path.
                 */
                if (check_path(css, econtext->ecxt_scantuple))
                {
                    path_entry **prebuilt_path_array = NULL;
                    path_entry **found_path_array = NULL;
                    int path_length =
                        list_length(css->path->target_nodes);

                    prebuilt_path_array = prebuild_path(node);

                    found_path_array =
                        find_duplicate_path(node, prebuilt_path_array);

                    if (found_path_array)
                    {
                        free_path_entry_array(prebuilt_path_array,
                                              path_length);
                        process_path(css, found_path_array, false);

                        /* ON MATCH SET: path was found as duplicate */
                        if (css->on_match_set_info)
                            apply_update_list(&css->css,
                                              css->on_match_set_info);
                    }
                    else
                    {
                        created_path *new_path =
                            palloc0(sizeof(created_path));

                        preserve_path_properties(
                            prebuilt_path_array, path_length,
                            estate->es_query_cxt);
                        new_path->next = css->created_paths_list;
                        new_path->entry = prebuilt_path_array;
                        css->created_paths_list = new_path;

                        process_path(css, prebuilt_path_array, true);
                        mark_scan_slot_valid(econtext->ecxt_scantuple);

                        /* ON CREATE SET: path was just created */
                        if (css->on_create_set_info &&
                            !css->on_create_handled)
                            apply_update_list(&css->css,
                                              css->on_create_set_info);
                    }
                }
                else
                {
                    /* ON MATCH SET: path already existed from lateral join */
                    if (css->on_match_set_info)
                        apply_update_list(&css->css, css->on_match_set_info);
                }

                /* Project the result and save a copy */
                econtext->ecxt_scantuple =
                    ExecProject(node->ss.ps.lefttree->ps_ProjInfo);
                projected = ExecProject(node->ss.ps.ps_ProjInfo);

                htup = ExecCopySlotHeapTuple(projected);
                css->eager_tuples =
                    lappend(css->eager_tuples, htup);
            }

            css->eager_buffer_filled = true;
        }

        /* Non-terminal: return the next buffered row (or NULL if empty) */
        if (!terminal && css->eager_buffer_filled)
        {
            if (css->eager_tuples_index < list_length(css->eager_tuples))
            {
                HeapTuple htup;
                TupleTableSlot *result_slot =
                    node->ss.ps.ps_ResultTupleSlot;

                htup = (HeapTuple)
                    list_nth(css->eager_tuples, css->eager_tuples_index);
                css->eager_tuples_index++;

                ExecForceStoreHeapTuple(htup, result_slot, false);
                return result_slot;
            }

            return NULL;
        }

        /*
         * Terminal: process all tuples and return NULL.
         */
        do
        {
            /* Release scratch retained by the preceding input row. */
            ResetExprContext(econtext);
            ResetPerTupleExprContext(estate);

            /* Process the subtree first */
            Decrement_Estate_CommandId(estate)
            slot = ExecProcNode(node->ss.ps.lefttree);
            Increment_Estate_CommandId(estate)

            if (TupIsNull(slot))
            {
                break;
            }

            /* setup the scantuple that the process_path needs */
            econtext->ecxt_scantuple =
                node->ss.ps.lefttree->ps_ProjInfo->pi_exprContext->ecxt_scantuple;

            /*
             * Check the subtree to see if the lateral join representing the
             * MERGE path found results. If not, we need to create the path.
             */
            if (check_path(css, econtext->ecxt_scantuple))
            {
                path_entry **prebuilt_path_array = NULL;
                path_entry **found_path_array = NULL;
                int path_length = list_length(css->path->target_nodes);

                prebuilt_path_array = prebuild_path(node);

                found_path_array = find_duplicate_path(node,
                                                       prebuilt_path_array);

                if (found_path_array)
                {
                    free_path_entry_array(prebuilt_path_array, path_length);
                    process_path(css, found_path_array, false);

                    /* ON MATCH SET: path was found as duplicate */
                    if (css->on_match_set_info)
                        apply_update_list(&css->css, css->on_match_set_info);
                }
                else
                {
                    created_path *new_path = palloc0(sizeof(created_path));

                    preserve_path_properties(prebuilt_path_array, path_length,
                                             estate->es_query_cxt);
                    new_path->next = css->created_paths_list;
                    new_path->entry = prebuilt_path_array;
                    css->created_paths_list = new_path;

                    process_path(css, prebuilt_path_array, true);
                    mark_scan_slot_valid(econtext->ecxt_scantuple);

                    /* ON CREATE SET: path was just created */
                    if (css->on_create_set_info && !css->on_create_handled)
                        apply_update_list(&css->css, css->on_create_set_info);
                }
            }
            else
            {
                /* ON MATCH SET: path already existed from lateral join */
                if (css->on_match_set_info)
                    apply_update_list(&css->css, css->on_match_set_info);
            }

        } while (true);

        return NULL;

    }
    else if (terminal)
    {
        /*
         * Case 2: MERGE is the first clause and there are no following clauses
         *
         * For case 2, check to see if we found the pattern, if not create it.
         * Return NULL in either cases, because no rows are expected.
         */
        process_simple_merge(node);

        /*
         * Case 2 always returns NULL the first time exec_cypher_merge is
         * called.
         */
        return NULL;
    }
    else
    {
        /*
         * Case 3: MERGE is the first clause and there are following clauses.
         *
         * Case three has two subcases:
         *
         * 1. The already path exists.
         * 2. The path does not exist.
         */

        /*
         * Part of Case 2.
         *
         * If created_new_path is marked as true. The path did not exist and
         * MERGE created it. We have already passed that information up the
         * execution tree, and now we tell MERGE's parents in the execution
         * tree there is no more tuples to pass.
         */
        if (css->created_new_path)
        {
            /*
             * If the created_new_path is set to true. Then MERGE should not
             * have found a path, because this should only be set to true if
             * merge found sub-case 1
             */
            Assert(css->found_a_path == false);

            return NULL;
        }

        /*
         * Process the subtree. The subtree will only consist of the MERGE
         * path.
         */
        ResetExprContext(econtext);
        ResetPerTupleExprContext(estate);
        Decrement_Estate_CommandId(estate)
        slot = ExecProcNode(node->ss.ps.lefttree);
        Increment_Estate_CommandId(estate)

        if (!TupIsNull(slot))
        {
            /*
             * Part of Sub-Case 1.
             *
             * If we found a path, mark the found_a_path flag to true and
             * pass the tuple to the next execution tree. When the path
             * exists, we don't need to create/modify anything.
             */
            css->found_a_path = true;

            /* ON MATCH SET: path already exists */
            if (css->on_match_set_info)
            {
                econtext->ecxt_scantuple =
                    node->ss.ps.lefttree->ps_ProjInfo->pi_exprContext->ecxt_scantuple;
                apply_update_list(&css->css, css->on_match_set_info);
            }

            econtext->ecxt_scantuple = ExecProject(node->ss.ps.lefttree->ps_ProjInfo);
            return ExecProject(node->ss.ps.ps_ProjInfo);
        }
        else if (TupIsNull(slot) && css->found_a_path)
        {
            /*
             * Part of Sub-Case 2.
             *
             * MERGE found the path(s) that already exists and we are done passing
             * all the found path(s) up the execution tree.
             */
            return NULL;
        }
        else
        {
            /*
             * Part of Sub-Case 1.
             *
             * MERGE could not find the path in memory and the sub-node in the
             * execution tree returned NULL. We need to create the path and
             * pass the tuple to the next execution node. The subtrees will
             * begin its cleanup process when there are no more tuples found.
             * So we will need to create a TupleTableSlot and populate with the
             * information from the newly created path that the query needs.
             */
            SubqueryScanState *sss = NULL;
            econtext = node->ss.ps.ps_ExprContext;
            sss = (SubqueryScanState *)node->ss.ps.lefttree;

            /*
             * Our child execution node is always a subquery. If not there
             * is an issue.
             */
            Assert(IsA(sss, SubqueryScanState));

            /*
             * found_a_path should only be set to true if MERGE is following
             * sub-case 2.
             */
            Assert(css->found_a_path == false);

            /*
             * This block of sub-case 1 should only be executed once. To
             * create the single path if the path does not exist. If we find
             * ourselves here again, the internal state of the MERGE execution
             * node was incorrectly altered.
             */
            Assert(css->created_new_path == false);

            /*
             *  Postgres cleared the child tuple table slot, we need to remake
             *  it.
             */
            ExecInitScanTupleSlot(estate, &sss->ss,
                                  ExecGetResultType(sss->subplan),
                                  &TTSOpsVirtual);

            /* setup the scantuple that the process_path needs */
            econtext->ecxt_scantuple = sss->ss.ss_ScanTupleSlot;

            /*
             * Initialize the scan tuple slot as all-null before process_path
             * populates it with the created entities. This ensures the slot
             * is properly set up for apply_update_list.
             */
            mark_tts_isnull(econtext->ecxt_scantuple);

            /* create the path */
            process_path(css, NULL, true);

            /* mark the slot as valid so tts_nvalid reflects natts */
            mark_scan_slot_valid(econtext->ecxt_scantuple);

            /* ON CREATE SET: path was just created */
            if (css->on_create_set_info && !css->on_create_handled)
                apply_update_list(&css->css, css->on_create_set_info);

            /* mark the create_new_path flag to true. */
            css->created_new_path = true;

            /*
             * make the subquery's projection scan slot be the tuple table we
             * created and run the projection logic.
             */
            sss->ss.ps.ps_ProjInfo->pi_exprContext->ecxt_scantuple =
                                                        econtext->ecxt_scantuple;

            /* assign this to be our scantuple */
            econtext->ecxt_scantuple = ExecProject(node->ss.ps.lefttree->ps_ProjInfo);

            /*
             *  run the merge's projection logic and pass to its parent
             *  execution node
             */
            return ExecProject(node->ss.ps.ps_ProjInfo);
        }
    }
}


/*
 * Function called at the end of the execution phase to cleanup
 * MERGE.
 */
static void end_cypher_merge(CustomScanState *node)
{
    cypher_merge_custom_scan_state *css =
        (cypher_merge_custom_scan_state *)node;
    cypher_create_path *path = css->path;
    ListCell *lc = NULL;
    int path_length = list_length(path->target_nodes);

    /* increment the command counter */
    CommandCounterIncrement();

    /* invalidate VLE cache if merge created anything */
    if (css->created_new_path)
    {
        increment_graph_version(css->graph_oid);
    }

    ExecEndNode(node->ss.ps.lefttree);

    foreach (lc, path->target_nodes)
    {
        cypher_target_node *cypher_node = (cypher_target_node *)lfirst(lc);

        if (!CYPHER_TARGET_NODE_INSERT_ENTITY(cypher_node->flags))
        {
            continue;
        }

        /* close all indices for the node */
        ExecCloseIndices(cypher_node->resultRelInfo);

        /* close the relation itself */
        table_close(cypher_node->resultRelInfo->ri_RelationDesc,
                    RowExclusiveLock);
    }

    /* free up our created paths lists */
    while (css->created_paths_list != NULL)
    {
        created_path *next = css->created_paths_list->next;
        path_entry **entry = css->created_paths_list->entry;

        /* free up the path array elements */
        free_path_entry_array(entry, path_length);

        /* free up the created_path container */
        pfree_if_not_null(css->created_paths_list);

        css->created_paths_list = next;
    }

    /* free the eager buffer if it was used */
    if (css->eager_tuples != NIL)
    {
        ListCell *lc2;

        foreach(lc2, css->eager_tuples)
        {
            heap_freetuple((HeapTuple) lfirst(lc2));
        }
        list_free(css->eager_tuples);
        css->eager_tuples = NIL;
    }
}

/*
 * Rescan is mostly used by join execution nodes, and several others.
 * Since we are creating data here its not safe to rescan the node. Throw
 * an error and try to help the uer understand what went wrong.
 */
static void rescan_cypher_merge(CustomScanState *node)
{
    ereport(ERROR,
            (errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
                     errmsg("cypher merge clause cannot be rescanned"),
                     errhint("its unsafe to use joins in a query with a Cypher MERGE clause")));
}

/*
 * Extracts the metadata information that MERGE needs from the
 * merge_custom_scan node and creates the cypher_merge_custom_scan_state
 * for the execution phase.
 */
Node *create_cypher_merge_plan_state(CustomScan *cscan)
{
    cypher_merge_custom_scan_state *cypher_css =
        palloc0(sizeof(cypher_merge_custom_scan_state));
    cypher_merge_information *merge_information;
    char *serialized_data = NULL;
    Const *c = NULL;

    cypher_css->cs = cscan;

    /* get the serialized data structure from the Const and deserialize it. */
    c = linitial(cscan->custom_private);
    serialized_data = (char *)c->constvalue;
    merge_information = stringToNode(serialized_data);

    Assert(is_ag_node(merge_information, cypher_merge_information));

    cypher_css->merge_information = merge_information;
    cypher_css->flags = merge_information->flags;
    cypher_css->merge_function_attr = merge_information->merge_function_attr;
    cypher_css->path = merge_information->path;
    cypher_css->created_new_path = false;
    cypher_css->found_a_path = false;
    cypher_css->graph_oid = merge_information->graph_oid;
    cypher_css->on_match_set_info = merge_information->on_match_set_info;
    cypher_css->on_create_set_info = merge_information->on_create_set_info;

    cypher_css->css.ss.ps.type = T_CustomScanState;
    cypher_css->css.methods = &cypher_merge_exec_methods;

    return (Node *)cypher_css;
}

/*
 * Creates the vertex entity, returns the vertex's id in case the caller is
 * the create_edge function.
 */
static Datum merge_vertex(cypher_merge_custom_scan_state *css,
                          cypher_target_node *node, ListCell *next, List *list,
                          path_entry **path_array, int path_index,
                          bool should_insert)
{
    bool isNull;
    Datum id;
    EState *estate = css->css.ss.ps.state;
    ExprContext *econtext = css->css.ss.ps.ps_ExprContext;
    ResultRelInfo *resultRelInfo = node->resultRelInfo;
    TupleTableSlot *elemTupleSlot = node->elemTupleSlot;
    TupleTableSlot *scanTupleSlot = econtext->ecxt_scantuple;

    Assert(node->type == LABEL_KIND_VERTEX);

    /*
     * Vertices in a path might already exists. If they do get the id
     * to pass to the edges before and after it. Otherwise, insert the
     * new vertex into it's table and then pass the id along.
     */
    if (CYPHER_TARGET_NODE_INSERT_ENTITY(node->flags))
    {
        ResultRelInfo **old_estate_es_result_relations = NULL;
        Datum prop;

        /*
         * Set estate's result relation to the vertex's result
         * relation.
         *
         * Note: This obliterates what was their previously
         */

        /* save the old result relation info */
        old_estate_es_result_relations = estate->es_result_relations;

        estate->es_result_relations = &resultRelInfo;

        /*
         * Only clear and null-init the slot when we will actually insert. On a
         * matched MERGE the slot is never materialized (the output is built from
         * id/prop directly), so the null-init memset would be wasted work that
         * scales with any user-added columns (issue #2450 review follow-up).
         */
        if (should_insert)
        {
            clear_entity_slot(elemTupleSlot);
        }

        /* if we not are going to insert, we need our structure pointers */
        if (should_insert == false &&
            (path_array == NULL || path_array[path_index] == NULL))
        {
            ereport(ERROR,
                    (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
                             errmsg("invalid input parameter combination")));
        }

        /*
         * If we shouldn't insert the vertex, we need to retrieve it from the
         * storage structure.
         */
        if (should_insert == false &&
            path_array != NULL &&
            path_array[path_index] != NULL)
        {
            isNull = path_array[path_index]->id_isNull;
            id = isNull ? (Datum) 0 :
                          GRAPHID_GET_DATUM(path_array[path_index]->id);
        }
        /*
         * Otherwise, we need to retrieve the vertex normally and store its
         * unique values if the storage structure exists.
         */
        else if (should_insert == true)
        {
            /* get the next graphid for this vertex */
            id = ExecEvalExpr(node->id_expr_state, econtext, &isNull);

            if (path_array != NULL && path_array[path_index] != NULL)
            {
                /* store it */
                path_array[path_index]->id = isNull ? 0 :
                                                      DATUM_GET_GRAPHID(id);
                path_array[path_index]->id_isNull = isNull;
            }
        }
        else
        {
            ereport(ERROR,
                    (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
                             errmsg("invalid input parameter combination")));
        }

        /* put the id values into the tuple slot */
        elemTupleSlot->tts_values[vertex_tuple_id] = id;
        elemTupleSlot->tts_isnull[vertex_tuple_id] = isNull;

        /*
         * Retrieve the properties and isNull values if the storage structure
         * exists.
         */
        if (path_array != NULL && path_array[path_index] != NULL)
        {
            if (!should_insert && path_array[path_index]->has_final_prop)
            {
                prop = path_array[path_index]->final_prop;
                isNull = path_array[path_index]->final_prop_isNull;
            }
            else
            {
                prop = path_array[path_index]->prop;
                isNull = path_array[path_index]->prop_isNull;
            }
        }
        /* otherwise, get them normally */
        else
        {
            /* get the properties for this vertex */
            prop = ExecEvalExpr(node->prop_expr_state, econtext, &isNull);
        }

        /* put the prop values into the tuple slot */
        elemTupleSlot->tts_values[vertex_tuple_properties] = prop;
        elemTupleSlot->tts_isnull[vertex_tuple_properties] = isNull;

        /*
         * Insert the new vertex.
         *
         * Depending on the currentCommandId, we need to do this one of two
         * different ways -
         *
         * 1) If they are equal, the currentCommandId hasn't been used for an
         *    update, or it hasn't been incremented after being used. In either
         *    case, we need to use the current one and then increment it so that
         *    the following commands will have visibility of this update. Note,
         *    it isn't our job to update the currentCommandId first and then do
         *    this check.
         *
         * 2) If they are not equal, the currentCommandId has been used and/or
         *    updated. In this case, we can't use it. Otherwise our update won't
         *    be visible to anything that follows, until the currentCommandId is
         *    updated again. Remember, visibility is, greater than but not equal
         *    to, the currentCommandID used for the update. So, in this case we
         *    need to use the original currentCommandId when begin_cypher_merge
         *    was initiated as everything under this instance of merge needs to
         *    be based off of that initial currentCommandId. This allows the
         *    following command to see the updates generated by this instance of
         *    merge.
         */
        if (should_insert && css->defer_inserts)
        {
            queue_pending_insert(css, node, resultRelInfo, elemTupleSlot,
                                 id, (Datum) 0, (Datum) 0, prop, isNull, path_index);
        }
        else if (should_insert &&
            css->base_currentCommandId == GetCurrentCommandId(false))
        {
            insert_entity_tuple(resultRelInfo, elemTupleSlot, estate);

            /*
             * Increment the currentCommandId since we processed an update. We
             * don't want to do this outside of this block because we don't want
             * to inadvertently or unnecessarily update the commandCounterId of
             * another command.
             */
            CommandCounterIncrement();
        }
        else if (should_insert)
        {
            insert_entity_tuple_cid(resultRelInfo, elemTupleSlot, estate,
                                    css->base_currentCommandId);
        }

        /* restore the old result relation info */
        estate->es_result_relations = old_estate_es_result_relations;

        /*
         * When the vertex is used by clauses higher in the execution tree
         * we need to create a vertex datum. When the vertex is a variable,
         * add to the scantuple slot. When the vertex is part of a path
         * variable, add to the list.
         */
        if (CYPHER_TARGET_NODE_OUTPUT(node->flags))
        {
            Datum result;

            /* make the vertex agtype */
            result = make_vertex(id, string_to_agtype(node->label_name), prop);

            /* append to the path list */
            if (CYPHER_TARGET_NODE_IN_PATH(node->flags))
            {
                css->path_values = lappend(css->path_values,
                                           DatumGetPointer(result));
            }

            /*
             * Put the vertex in the correct spot in the scantuple, so parent
             * execution nodes can reference the newly created variable.
             */
            if (CYPHER_TARGET_NODE_IS_VARIABLE(node->flags))
            {
                bool debug_flag = false;
                int tuple_position = node->tuple_position - 1;

                /*
                 * We need to make sure that the tuple_position is within the
                 * boundaries of the tuple's number of attributes. Otherwise, it
                 * will corrupt memory. The cases where it doesn't fall within
                 * are usually due to a variable that is specified but there
                 * isn't a RETURN clause. In these cases we just don't bother to
                 * store the value.
                 */
                if (!debug_flag &&
                    (tuple_position < scanTupleSlot->tts_tupleDescriptor->natts ||
                     scanTupleSlot->tts_tupleDescriptor->natts != 1))
                {
                    /* store the result */
                    scanTupleSlot->tts_values[tuple_position] = result;
                    scanTupleSlot->tts_isnull[tuple_position] = false;
                }
            }
        }
    }
    /*
     * If we have the storage structure pointers, we have already retrieved the
     * ID from the datum in the scan tuple, so just retrieve it from the
     * structure.
     */
    else if (path_array != NULL && path_array[path_index] != NULL)
    {
        /* retrieve the id of the vertex */
        id = GRAPHID_GET_DATUM(path_array[path_index]->id);

        /*
         * Add the Datum to the list of entities for creating the path variable
         */
        if (CYPHER_TARGET_NODE_IN_PATH(node->flags))
        {
            Datum vertex = scanTupleSlot->tts_values[node->tuple_position - 1];
            css->path_values = lappend(css->path_values,
                                       DatumGetPointer(vertex));
        }
    }
    else
    {
        agtype *a = NULL;
        Datum d;
        agtype_value *v = NULL;
        agtype_value *id_value = NULL;

        /* check that the variable isn't NULL */
        if (scanTupleSlot->tts_isnull[node->tuple_position - 1])
        {
            ereport(ERROR,
                    (errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
                     errmsg("Existing variable %s cannot be NULL in MERGE clause",
                            node->variable_name)));
        }

        /* get the vertex agtype in the scanTupleSlot */
        d = scanTupleSlot->tts_values[node->tuple_position - 1];
        a = DATUM_GET_AGTYPE_P(d);

        /* Convert to an agtype value */
        v = get_ith_agtype_value_from_container(&a->root, 0);

        if (v->type != AGTV_VERTEX)
        {
            ereport(ERROR,
                    (errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
                     errmsg("agtype must resolve to a vertex")));
        }

        /* extract the id agtype field */
        id_value = GET_AGTYPE_VALUE_OBJECT_VALUE(v, "id");

        /* extract the graphid and cast to a Datum */
        id = GRAPHID_GET_DATUM(id_value->val.int_value);

        /*
         * Its possible the variable has already been deleted. There are two
         * ways this can happen. One is the query explicitly deleted the
         * variable, the is_deleted flag will catch that. However, it is
         * possible the user deleted the vertex using another variable name. We
         * need to scan the table to find the vertex's current status relative
         * to this CREATE clause. If the variable was initially created in this
         * clause, we can skip this check, because the transaction system
         * guarantees that nothing can happen to that tuple, as far as we are
         * concerned with at this time.
         */
        if (!SAFE_TO_SKIP_EXISTENCE_CHECK(node->flags))
        {
            if (!entity_exists(estate, css->graph_oid, DATUM_GET_GRAPHID(id)))
            {
                ereport(ERROR,
                    (errcode(ERRCODE_OBJECT_NOT_IN_PREREQUISITE_STATE),
                     errmsg("vertex assigned to variable %s was deleted",
                            node->variable_name)));
            }
        }

        /*
         * Add the Datum to the list of entities for creating the path variable
         */
        if (CYPHER_TARGET_NODE_IN_PATH(node->flags))
        {
            Datum vertex = scanTupleSlot->tts_values[node->tuple_position - 1];
            css->path_values = lappend(css->path_values,
                                       DatumGetPointer(vertex));
        }
    }

    /* If the path continues, create the next edge, passing the vertex's id. */
    if (next != NULL)
    {
        merge_edge(css, lfirst(next), id, lnext(list, next), list,
                   path_array, path_index+1, should_insert);
    }

    return id;
}

/*
 * Create the edge entity.
 */
static void merge_edge(cypher_merge_custom_scan_state *css,
                       cypher_target_node *node, Datum prev_vertex_id,
                       ListCell *next, List *list,
                       path_entry **path_array, int path_index,
                       bool should_insert)
{
    bool isNull;
    EState *estate = css->css.ss.ps.state;
    ExprContext *econtext = css->css.ss.ps.ps_ExprContext;
    ResultRelInfo *resultRelInfo = node->resultRelInfo;
    ResultRelInfo **old_estate_es_result_relations = NULL;
    TupleTableSlot *elemTupleSlot = node->elemTupleSlot;
    Datum id;
    Datum start_id, end_id, next_vertex_id;
    List *prev_path = css->path_values;
    Datum prop;

    Assert(node->type == LABEL_KIND_EDGE);
    Assert(lfirst(next) != NULL);

    /*
     * Create the next vertex before creating the edge. We need the
     * next vertex's id.
     */
    css->path_values = NIL;
    next_vertex_id = merge_vertex(css, lfirst(next), lnext(list, next), list,
                                  path_array, path_index+1, should_insert);

    /*
     * Set the start and end vertex ids
     */
    if (node->dir == CYPHER_REL_DIR_RIGHT || node->dir == CYPHER_REL_DIR_NONE)
    {
        /* create pattern (prev_vertex)-[edge]->(next_vertex) */
        start_id = prev_vertex_id;
        end_id = next_vertex_id;
    }
    else if (node->dir == CYPHER_REL_DIR_LEFT)
    {
        /* create pattern (prev_vertex)<-[edge]-(next_vertex) */
        start_id = next_vertex_id;
        end_id = prev_vertex_id;
    }
    else
    {
        ereport(ERROR,
                (errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
                 errmsg("edge direction must be specified in a MERGE clause")));
    }

    /*
     * Set estate's result relation to the vertex's result
     * relation.
     *
     * Note: This obliterates what was their previously
     */

    /* save the old result relation info */
    old_estate_es_result_relations = estate->es_result_relations;

    estate->es_result_relations = &resultRelInfo;

    /*
     * Only clear and null-init the slot when we will actually insert. On a
     * matched MERGE the slot is never materialized (the output is built from
     * id/prop directly), so the null-init memset would be wasted work that
     * scales with any user-added columns (issue #2450 review follow-up).
     */
    if (should_insert)
    {
        clear_entity_slot(elemTupleSlot);
    }

    /* if we not are going to insert, we need our structure pointers */
    if (should_insert == false &&
        (path_array == NULL || path_array[path_index] == NULL))
    {
        ereport(ERROR,
                (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
                         errmsg("invalid input parameter combination")));
    }

    /*
     * If we shouldn't insert the edge, we need to retrieve the entire edge from
     * the storage structure.
     */
    if (should_insert == false &&
        path_array != NULL &&
        path_array[path_index] != NULL)
    {
        isNull = path_array[path_index]->id_isNull;
        id = isNull ? (Datum) 0 :
                      GRAPHID_GET_DATUM(path_array[path_index]->id);
        start_id = GRAPHID_GET_DATUM(path_array[path_index]->start_id);
        end_id = GRAPHID_GET_DATUM(path_array[path_index]->end_id);
    }
    /*
     * Otherwise, we need to get the edge's ID and store its unique values if
     * the storage structure exists
     */
    else if (should_insert == true)
    {
        /* get the next graphid for this edge */
        id = ExecEvalExpr(node->id_expr_state, econtext, &isNull);

        if (path_array != NULL && path_array[path_index] != NULL)
        {
            /* store it */
            path_array[path_index]->id = isNull ? 0 : DATUM_GET_GRAPHID(id);
            path_array[path_index]->id_isNull = isNull;
            path_array[path_index]->start_id = DATUM_GET_GRAPHID(start_id);
            path_array[path_index]->end_id = DATUM_GET_GRAPHID(end_id);
        }
    }
    else
    {
        ereport(ERROR,
                (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
                         errmsg("invalid input parameter combination")));
    }

    /* put the id values into the tuple slot */
    elemTupleSlot->tts_values[edge_tuple_id] = id;
    elemTupleSlot->tts_isnull[edge_tuple_id] = isNull;

    /* Graph id for the starting vertex */
    elemTupleSlot->tts_values[edge_tuple_start_id] = start_id;
    elemTupleSlot->tts_isnull[edge_tuple_start_id] = false;

    /* Graph id for the ending vertex */
    elemTupleSlot->tts_values[edge_tuple_end_id] = end_id;
    elemTupleSlot->tts_isnull[edge_tuple_end_id] = false;

    /*
     * Retrieve the properties and isNull values if the storage structure
     * exists.
     */
    if (path_array != NULL && path_array[path_index] != NULL)
    {
        if (!should_insert && path_array[path_index]->has_final_prop)
        {
            prop = path_array[path_index]->final_prop;
            isNull = path_array[path_index]->final_prop_isNull;
        }
        else
        {
            prop = path_array[path_index]->prop;
            isNull = path_array[path_index]->prop_isNull;
        }
    }
    /* otherwise, get them normally */
    else
    {
        /* get the properties for this edge */
        prop = ExecEvalExpr(node->prop_expr_state, econtext, &isNull);
    }

    /* store the properties in the tuple slot */
    elemTupleSlot->tts_values[edge_tuple_properties] = prop;
    elemTupleSlot->tts_isnull[edge_tuple_properties] = isNull;

    /*
     * Insert the new edge.
     *
     * Depending on the currentCommandId, we need to do this one of two
     * different ways -
     *
     * 1) If they are equal, the currentCommandId hasn't been used for an
     *    update, or it hasn't been incremented after being used. In either
     *    case, we need to use the current one and then increment it so that
     *    the following commands will have visibility of this update. Note,
     *    it isn't our job to update the currentCommandId first and then do
     *    this check.
     *
     * 2) If they are not equal, the currentCommandId has been used and/or
     *    updated. In this case, we can't use it. Otherwise our update won't
     *    be visible to anything that follows, until the currentCommandId is
     *    updated again. Remember, visibility is, greater than but not equal
     *    to, the currentCommandID used for the update. So, in this case we
     *    need to use the original currentCommandId when begin_cypher_merge
     *    was initiated as everything under this instance of merge needs to
     *    be based off of that initial currentCommandId. This allows the
     *    following command to see the updates generated by this instance of
     *    merge.
     */
    if (should_insert && css->defer_inserts)
    {
        queue_pending_insert(css, node, resultRelInfo, elemTupleSlot,
                             id, start_id, end_id, prop, isNull, path_index);
    }
    else if (should_insert &&
        css->base_currentCommandId == GetCurrentCommandId(false))
    {
        insert_entity_tuple(resultRelInfo, elemTupleSlot, estate);

        /*
         * Increment the currentCommandId since we processed an update. We
         * don't want to do this outside of this block because we don't want
         * to inadvertently or unnecessarily update the commandCounterId of
         * another command.
         */
        CommandCounterIncrement();
    }
    else if (should_insert)
    {
        insert_entity_tuple_cid(resultRelInfo, elemTupleSlot, estate,
                                    css->base_currentCommandId);
    }

    /* restore the old result relation info */
    estate->es_result_relations = old_estate_es_result_relations;

    /*
     * When the edge is used by clauses higher in the execution tree
     * we need to create an edge datum. When the edge is a variable,
     * add to the scantuple slot. When the edge is part of a path
     * variable, add to the list.
     */
    if (CYPHER_TARGET_NODE_OUTPUT(node->flags))
    {
        Datum result;

        result = make_edge(id, start_id, end_id,
                           string_to_agtype(node->label_name), prop);

        /* add the Datum to the list of entities for creating the path variable */
        if (CYPHER_TARGET_NODE_IN_PATH(node->flags))
        {
            prev_path = lappend(prev_path, DatumGetPointer(result));
            css->path_values = list_concat(prev_path, css->path_values);
        }

        /* Add the entity to the TupleTableSlot if necessary */
        if (CYPHER_TARGET_NODE_IS_VARIABLE(node->flags))
        {
            TupleTableSlot *scantuple = econtext->ecxt_scantuple;
            bool debug_flag = false;
            int tuple_position = node->tuple_position - 1;

            /*
             * We need to make sure that the tuple_position is within the
             * boundaries of the tuple's number of attributes. Otherwise, it
             * will corrupt memory. The cases where it doesn't fall within are
             * usually due to a variable that is specified but there isn't a
             * RETURN clause. In these cases we just don't bother to store the
             * value.
             */
             if (!debug_flag &&
                 (tuple_position < scantuple->tts_tupleDescriptor->natts ||
                  scantuple->tts_tupleDescriptor->natts != 1))
            {
                /* store the result */
                scantuple->tts_values[tuple_position] = result;
                scantuple->tts_isnull[tuple_position] = false;
            }
        }
    }
}
