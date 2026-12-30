"""Build the definition side of the WebIDL catalog from Blink's resolved IDL."""
import gzip
from itertools import chain
import json
from pathlib import Path
import sys


def source(item):
    result = {}
    if getattr(item, 'debug_info', None):
        result['source'] = str(item.debug_info.location)
    attrs = getattr(item, 'extended_attributes', None)
    if attrs:
        result['attributes'] = attrs.syntactic_form
    if getattr(item, 'owner_mixin', None):
        result['mixin'] = item.owner_mixin.identifier
    if hasattr(item, 'arguments'):
        result['arguments'] = [arg.idl_type.syntactic_form for arg in item.arguments]
    return result


def members(owner, kind):
    def member(item, name, role, location=None):
        attrs = getattr(item, 'extended_attributes', ())
        if location is None:
            if kind == 'namespaces' or getattr(item, 'is_static', False):
                location = 'static'
            elif 'LegacyUnforgeable' in attrs or 'Global' in owner.extended_attributes:
                location = 'instance'
            else:
                location = 'prototype'
        result = dict(name=f'{owner.identifier}.{name}', kind=role,
                      location=location, **source(item))
        if 'NoAllocDirectCall' in attrs:
            result['fastApi'] = True
        if 'CachedAccessor' in attrs:
            result['cachedAccessor'] = True
        return result

    collections = [getattr(owner, name, None) for name in ('iterable', 'async_iterable', 'maplike', 'setlike')]
    sources = [owner] + [item for item in collections if item]
    for attr in chain.from_iterable(getattr(item, 'attributes', ()) for item in sources):
        yield member(attr, attr.identifier + '#get', 'getter')
        if not attr.is_readonly or any(key in attr.extended_attributes for key in
                                      ('PutForwards', 'Replaceable', 'LegacyLenientSetter')):
            yield member(attr, attr.identifier + '#set', 'setter')
    for op in chain.from_iterable(getattr(item, 'operations', ()) for item in sources):
        if op.identifier:
            yield member(op, op.identifier, 'operation')
        elif op.is_stringifier:
            yield member(op, 'toString', 'stringifier')
    for const in getattr(owner, 'constants', ()):
        yield member(const, const.identifier, 'constant',
                     'static' if kind in ('namespaces', 'callback_interfaces') else 'static+prototype')
    for ctor in getattr(owner, 'constructors', ()):
        yield member(ctor, 'constructor', 'constructor', 'interface')
    for factory in getattr(owner, 'legacy_factory_functions', ()):
        yield member(factory, factory.identifier, 'factory', 'global')
    props = getattr(owner, 'indexed_and_named_properties', None)
    if props:
        for key in ('indexed', 'named'):
            for verb, suffix in [('Get', 'getter'), ('Set', 'setter'), ('Delete', 'deleter')]:
                op = getattr(props, f'own_{key}_{suffix}', None)
                if op:
                    yield member(op, f'[[{verb}{key.title()}]]', 'interceptor', 'instance')
    if kind == 'callback_functions':
        yield member(owner, '[[Call]]', 'callback', 'callback')
    for field in getattr(owner, 'own_members', ()):
        yield member(field, field.identifier, 'field', 'dictionary')


def catalog(db):
    definitions = []
    entries = []
    for kind in ('interfaces', 'interface_mixins', 'namespaces', 'callback_functions',
                 'callback_interfaces', 'sync_iterators', 'async_iterators', 'observable_arrays',
                 'dictionaries', 'enumerations', 'typedefs', 'union_types'):
        for obj in sorted(getattr(db, kind), key=lambda item: item.identifier):
            info = dict(name=obj.identifier, kind=kind, **source(obj))
            if getattr(getattr(obj, 'code_generator_info', None), 'for_testing', False):
                info['forTesting'] = True
            if getattr(obj, 'inherited', None):
                info['inherits'] = obj.inherited.identifier
            definitions.append(info)
            entries.extend(members(obj, kind))
    return dict(schema=1, definitions=definitions, members=entries)


if __name__ == '__main__':
    scripts, database, output = sys.argv[1:]
    sys.path.insert(0, scripts)
    import web_idl

    data = catalog(web_idl.Database.read_from_file(database))
    encoded = json.dumps(data, separators=(',', ':')).encode()
    compressed = gzip.compress(encoded, mtime=0)
    with Path(output).open('w', encoding='ascii') as header:
        header.write('constexpr unsigned char kIdlCatalog[] = {\n')
        for pos in range(0, len(compressed), 32):
            header.write(','.join(map(str, compressed[pos:pos+32])) + ',\n')
        header.write('};\n')
