"""Manifest for bounded parameter search across any declared training method."""
from executors.core_manifest import field, operation, port


def build(image):
    specification = field('Parameter range','A finite range or a fixed set of choices for one named training field.','object',
        properties={
            'type':field('Range type','Use float, integer or a finite choice list.',enum=['float','int','categorical']),
            'low':field('Minimum','Inclusive lower bound.','number'),
            'high':field('Maximum','Inclusive upper bound.','number'),
            'log':field('Logarithmic sampling','Sample orders of magnitude within the declared positive range.','boolean',default=False),
            'step':field('Step','Optional spacing between allowed values.','number',exclusiveMinimum=0),
            'choices':field('Allowed choices','A finite list of scalar values.','array',minItems=1,items={'type':['string','number','boolean']})},
        required=['type'],additionalProperties=False)
    parameters = {
        'space':field('Search ranges','Only these declared training fields can change between attempts.','object',minProperties=1,maxProperties=32,additionalProperties=specification,
            default={'learning_rate':{'type':'float','low':.000001,'high':.00005,'log':True}}),
        'metric':field('Development metric','A dot path or JSON pointer in the saved development result.',minLength=1,default='evaluation.hard_wer'),
        'direction':field('Selection direction','Choose whether smaller or larger metric values are better.',enum=['minimize','maximize'],default='minimize'),
        'max_trials':field('Maximum attempts','A hard limit. Failed or ineligible measured attempts also count.','integer',minimum=1,maximum=1000,default=2),
        'seed':field('Search seed','Repeat the same suggestion when replaying the same saved study version.','integer',minimum=0,maximum=2147482647,default=42),
        'constraints':field('Candidate limits','Every limit must pass before a candidate can be selected.','array',default=[],items={
            'type':'object','properties':{
                'metric':field('Measured value','A path in the complete development result.',minLength=1),
                'operator':field('Comparison','Use a maximum, minimum or exact scalar value.',enum=['lte','gte','eq']),
                'value':field('Limit','The required numeric or boolean value.',['number','boolean'])},
            'required':['metric','operator','value'],'additionalProperties':False})}
    command=['python3','-m','executors.search']
    ops=[operation('ask','Suggest bounded parameters','Get one suggestion within the frozen ranges and attempt limit.',
        [port('study','study','Previous study','The completed version after the preceding trial.',required=False)],
        [port('study','study','Pending study','The version with this pending trial.'),port('parameters','parameters','Parameter values','Values for a declared training parameter input.')],parameters,entrypoint=command),
        operation('tell','Record development result','Keep a complete development score and its exact saved candidate identity.',
        [port('study','study','Pending study','The study produced for this trial.'),port('candidate','artifact','Measured candidate','A complete saved development result.')],
        [port('study','study','Completed study','All measured trials, limits and candidate identities.'),port('report','report','Trial report','The measured value and constraint results.')],entrypoint=command),
        operation('best','Choose eligible trial','Select the best complete candidate that passed every declared constraint.',
        [port('study','study','Completed study','A study with no pending trial.'), port('baseline','artifact','Initial candidate','A complete development result to keep when trials do not improve it.',required=False)],
        [port('selection','report','Selected result','The exact saved graph result selected by the development metric.')],entrypoint=command)]
    ops[1]['metrics'] = [{'key':'objective','label':'Development objective','unit':'','direction':'informational'},{'key':'trial','label':'Trial index','unit':'','direction':'informational'}]
    ops.append(operation('rank', 'Compare measured candidates',
        'Wait for all declared branches, omit explicitly skipped candidates, and choose the best eligible saved model from complete development evidence.',
        [port('candidates', 'report', 'Development comparisons', 'At least one completed reference is required. Unselected conditional branches are omitted.', multiple=True, allow_skipped=True),
         port('devices', 'report', 'Device checks', 'One complete device check per candidate when device constraints are declared.', multiple=True, required=False, allow_skipped=True)],
        [port('selection', 'report', 'Selected saved model', 'Exact model stage and result identity, with all checked constraints.')],
        {**{key: parameters[key] for key in ['metric', 'direction', 'constraints']},
         'tie_breaker': field('Tie breaker', 'Optional numeric path. Prefer the smaller value when development quality is equal.', default='')},
        category='evaluate', entrypoint=['python3', '-m', 'executors.selection']))
    return {'schema_version':1,'id':'naim-search','version':'5','label':'Bounded parameter search',
        'description':'Optuna suggestions and immutable study versions. Held-out tests cannot select a winner.',
        'image':image,'families':['any'],'operations':ops}
