#!/usr/bin/env python3
"""Extract Rayfall builtin data from sig.c and generate knowledge graph data."""

import re
import json
import sys

def parse_sig_c(path):
    """Parse sig.c and extract builtin entries."""
    with open(path, 'r') as f:
        content = f.read()
    
    entries = []
    # Match entries like: {"name", "usage", "summary"},
    pattern = r'\{"([^"]+)",\s*"([^"]+)",\s*"([^"]+)"\}'
    for match in re.finditer(pattern, content):
        name, usage, summary = match.groups()
        entries.append({
            'name': name,
            'usage': usage,
            'summary': summary
        })
    
    return entries

def categorize(name):
    """Categorize a builtin by its name pattern."""
    if name.startswith('.'):
        parts = name[1:].split('.')
        return parts[0] if parts else 'misc'
    
    # Arithmetic
    if name in ['+', '-', '*', '/', '%', 'div', 'pow', 'neg', 'abs', 'floor', 'ceil', 'sqrt', 'log', 'exp', 'sin', 'cos', 'tan', 'asin', 'acos', 'atan']:
        return 'arithmetic'
    # Comparison
    if name in ['<', '>', '<=', '>=', '==', '!=', 'not', '&&', '||']:
        return 'comparison'
    # Aggregation
    if name in ['sum', 'avg', 'min', 'max', 'count', 'med', 'dev', 'var', 'first', 'last', 'distinct']:
        return 'aggregation'
    # Higher-order
    if name in ['map', 'filter', 'fold', 'scan', 'apply', 'pmap', 'each', 'any', 'all']:
        return 'higher-order'
    # Table operations
    if name in ['table', 'select', 'update', 'delete', 'insert', 'upsert', 'pivot', 'cols', 'meta']:
        return 'table'
    # Joins
    if 'join' in name:
        return 'join'
    # String
    if any(s in name for s in ['str', 'string', 'char', 'trim', 'split', 'join', 'upper', 'lower', 'substr']):
        return 'string'
    # Type operations
    if name in ['type', 'typeof', 'atom', 'vector', 'list', 'dict', 'null?', 'nil?']:
        return 'type'
    
    return 'misc'

def extract_namespaces(entries):
    """Extract namespace structure from builtin names."""
    namespaces = {}
    for e in entries:
        name = e['name']
        if name.startswith('.'):
            parts = name[1:].split('.')
            if len(parts) >= 1:
                ns = '.' + parts[0]
                if ns not in namespaces:
                    namespaces[ns] = []
                namespaces[ns].append(name)
    return namespaces

def build_relationships(entries):
    """Build relationship edges between concepts."""
    edges = []
    names = {e['name'] for e in entries}
    
    # Category-based relationships
    categories = {}
    for e in entries:
        cat = categorize(e['name'])
        if cat not in categories:
            categories[cat] = []
        categories[cat].append(e['name'])
    
    # 1. Same-category relationships — only adjacent pairs, not all pairs
    for cat, members in categories.items():
        for i in range(len(members) - 1):
            edges.append({
                'src': members[i],
                'dst': members[i + 1],
                'relation': 'related-to',
                'weight': 0.5
            })
    
    # 2. Namespace membership (part-of)
    for e in entries:
        name = e['name']
        if name.startswith('.'):
            parts = name[1:].split('.')
            if len(parts) >= 1:
                ns = '.' + parts[0]
                edges.append({
                    'src': name,
                    'dst': ns,
                    'relation': 'part-of',
                    'weight': 1.0
                })
                # Sub-namespace relationships
                if len(parts) >= 2:
                    subns = '.' + parts[0] + '.' + parts[1]
                    edges.append({
                        'src': name,
                        'dst': subns,
                        'relation': 'part-of',
                        'weight': 1.0
                    })
                    edges.append({
                        'src': subns,
                        'dst': ns,
                        'relation': 'part-of',
                        'weight': 1.0
                    })
    
    # 3. Specific known relationships
    known_relationships = [
        # Aggregations
        ('sum', 'avg', 'similar-to', 0.9),
        ('sum', 'min', 'similar-to', 0.8),
        ('sum', 'max', 'similar-to', 0.8),
        ('sum', 'count', 'similar-to', 0.8),
        ('avg', 'med', 'similar-to', 0.9),
        ('avg', 'dev', 'similar-to', 0.7),
        # Higher-order
        ('map', 'filter', 'similar-to', 0.9),
        ('map', 'fold', 'similar-to', 0.8),
        ('map', 'pmap', 'similar-to', 0.9),
        ('filter', 'fold', 'related-to', 0.7),
        ('fold', 'scan', 'similar-to', 0.9),
        # Joins
        ('inner-join', 'left-join', 'similar-to', 0.95),
        ('inner-join', 'asof-join', 'similar-to', 0.7),
        ('left-join', 'full-join', 'similar-to', 0.8),
        # Table operations
        ('select', 'update', 'similar-to', 0.8),
        ('select', 'delete', 'similar-to', 0.7),
        ('select', 'insert', 'related-to', 0.6),
        ('table', 'select', 'enables', 0.9),
        ('table', 'update', 'enables', 0.8),
        # Query clauses
        ('select', 'where', 'uses', 0.95),
        ('select', 'by', 'uses', 0.9),
        ('select', 'from', 'uses', 1.0),
        # Control flow
        ('if', 'do', 'related-to', 0.7),
        ('fn', 'map', 'enables', 0.9),
        ('fn', 'filter', 'enables', 0.9),
        ('fn', 'fold', 'enables', 0.8),
        # Arithmetic
        ('+', '-', 'similar-to', 0.9),
        ('+', '*', 'similar-to', 0.8),
        ('*', '/', 'similar-to', 0.9),
        # Comparison
        ('<', '>', 'similar-to', 0.9),
        ('<', '<=', 'similar-to', 0.95),
        ('==', '!=', 'similar-to', 0.95),
        # String
        ('.str.upper', '.str.lower', 'similar-to', 0.9),
        # CSV
        ('.csv.read', '.csv.write', 'similar-to', 0.9),
        # Graph
        ('.graph.build', '.graph.dfs', 'enables', 0.9),
        ('.graph.build', '.graph.bfs', 'enables', 0.9),
        ('.graph.dfs', '.graph.expand', 'similar-to', 0.8),
        ('.graph.shortest-path', '.graph.dijkstra', 'similar-to', 0.9),
        ('.graph.mst', '.graph.pagerank', 'related-to', 0.5),
        # Persistence
        ('.db.splayed.set', '.db.splayed.get', 'similar-to', 0.95),
        ('.db.parted.append', '.db.parted.get', 'similar-to', 0.9),
    ]
    
    for src, dst, rel, weight in known_relationships:
        if src in names or src.startswith('.'):
            if dst in names or dst.startswith('.'):
                edges.append({
                    'src': src,
                    'dst': dst,
                    'relation': rel,
                    'weight': weight
                })
    
    return edges

def assign_ids(entries, namespaces):
    """Assign integer IDs to all concepts."""
    concepts = {}
    next_id = 0
    
    # First, assign IDs to namespaces
    for ns in sorted(namespaces.keys()):
        concepts[ns] = next_id
        next_id += 1
    
    # Then sub-namespaces
    subnamespaces = set()
    for e in entries:
        name = e['name']
        if name.startswith('.'):
            parts = name[1:].split('.')
            if len(parts) >= 2:
                subns = '.' + parts[0] + '.' + parts[1]
                subnamespaces.add(subns)
    
    for subns in sorted(subnamespaces):
        if subns not in concepts:
            concepts[subns] = next_id
            next_id += 1
    
    # Then all builtins
    for e in entries:
        name = e['name']
        if name not in concepts:
            concepts[name] = next_id
            next_id += 1
    
    # Add synthetic concepts for query clauses
    synthetic = ['select', 'where', 'by', 'from', 'update', 'delete', 'insert', 'upsert', 'fn', 'if', 'do', 'set']
    for s in synthetic:
        if s not in concepts:
            concepts[s] = next_id
            next_id += 1
    
    return concepts, next_id

def main():
    sig_path = 'src/lang/sig.c'
    entries = parse_sig_c(sig_path)
    
    print(f"Extracted {len(entries)} builtins", file=sys.stderr)
    
    namespaces = extract_namespaces(entries)
    print(f"Found {len(namespaces)} namespaces", file=sys.stderr)
    
    concepts, num_concepts = assign_ids(entries, namespaces)
    print(f"Assigned {num_concepts} concept IDs", file=sys.stderr)
    
    edges = build_relationships(entries)
    print(f"Built {len(edges)} relationship edges", file=sys.stderr)
    
    # Convert edges to use integer IDs
    edge_ids = []
    for e in edges:
        src_id = concepts.get(e['src'])
        dst_id = concepts.get(e['dst'])
        if src_id is not None and dst_id is not None:
            edge_ids.append({
                'src': src_id,
                'dst': dst_id,
                'relation': e['relation'],
                'weight': e['weight']
            })
    
    print(f"Valid edges with IDs: {len(edge_ids)}", file=sys.stderr)
    
    # Output as JSON for inspection
    output = {
        'concepts': concepts,
        'entries': entries,
        'edges': edge_ids,
        'namespaces': {k: v for k, v in namespaces.items()}
    }
    
    with open('/tmp/kb_data.json', 'w') as f:
        json.dump(output, f, indent=2)
    
    print(f"Wrote /tmp/kb_data.json", file=sys.stderr)
    
    # Also generate a Rayfall script
    generate_rfl(concepts, entries, edge_ids, namespaces)

def generate_rfl(concepts, entries, edges, namespaces):
    """Generate a Rayfall script that builds the knowledge graph."""
    lines = []
    lines.append("; Rayfall Knowledge Graph — auto-generated from sig.c")
    lines.append("; Do not edit manually. Regenerate with scripts/extract_kb.py")
    lines.append("")
    
    # Concepts table
    lines.append("; === Concepts (nodes) ===")
    concept_ids = []
    concept_names = []
    concept_types = []
    concept_summaries = []
    
    # Build reverse mapping
    id_to_entry = {}
    for e in entries:
        name = e['name']
        if name in concepts:
            id_to_entry[concepts[name]] = e
    
    for name, cid in sorted(concepts.items(), key=lambda x: x[1]):
        concept_ids.append(str(cid))
        concept_names.append(f"'{name}")
        
        # Determine type
        if name.startswith('.'):
            parts = name[1:].split('.')
            if len(parts) == 1:
                concept_types.append("'namespace")
            else:
                concept_types.append("'sub-namespace")
        elif name in ['select', 'where', 'by', 'from', 'update', 'delete', 'insert', 'upsert', 'fn', 'if', 'do', 'set']:
            concept_types.append("'special-form")
        else:
            concept_types.append("'builtin")
        
        # Get summary
        if cid in id_to_entry:
            summary = id_to_entry[cid]['summary'].replace('"', '\\"')
            concept_summaries.append(f'"{summary}"')
        else:
            concept_summaries.append(f'"{name}"')
    
    lines.append(f"(set kb-concepts (table [id name type summary]")
    lines.append(f"  (list [{(' '.join(concept_ids))}]")
    lines.append(f"        [{' '.join(concept_names)}]")
    lines.append(f"        [{' '.join(concept_types)}]")
    lines.append(f"        (list {' '.join(concept_summaries)}))))")
    lines.append("")
    
    # Edges table
    lines.append("; === Edges (relationships) ===")
    edge_srcs = []
    edge_dsts = []
    edge_rels = []
    edge_weights = []
    
    for e in edges:
        edge_srcs.append(str(e['src']))
        edge_dsts.append(str(e['dst']))
        edge_rels.append(f"'{e['relation']}")
        edge_weights.append(str(e['weight']))
    
    lines.append(f"(set kb-edges (table [src dst relation weight]")
    lines.append(f"  (list [{(' '.join(edge_srcs))}]")
    lines.append(f"        [{(' '.join(edge_dsts))}]")
    lines.append(f"        [{' '.join(edge_rels)}]")
    lines.append(f"        [{(' '.join(edge_weights))}])))")
    lines.append("")
    
    # Build graph
    lines.append("; === Build graph ===")
    lines.append("(set kb-graph (.graph.build kb-edges 'src 'dst 'weight))")
    lines.append("(.graph.info kb-graph)")
    lines.append("")
    
    # Persist
    lines.append("; === Persist to disk ===")
    lines.append("(.db.splayed.set \"/tmp/rayforce_kb/concepts\" kb-concepts)")
    lines.append("(.db.splayed.set \"/tmp/rayforce_kb/edges\" kb-edges)")
    lines.append("; Knowledge graph built and persisted to /tmp/rayforce_kb/")
    
    with open('/tmp/kb_build.rfl', 'w') as f:
        f.write('\n'.join(lines))
    
    print(f"Wrote /tmp/kb_build.rfl", file=sys.stderr)

if __name__ == '__main__':
    main()
