"""Generate a complete reader experiment from registered data and model resources."""
from executors.core_manifest import field


def build(catalogue, trials=2):
    if not 1 <= trials <= 8: raise ValueError('choose between one and eight bounded trials')
    definitions = {block['type']:block for block in catalogue['blocks']}
    training_keys = [item['key'] for item in definitions['train']['fields']]
    protected = ['gpu_ids','dataset_artifact','dataset_sources','dataset_root','validation_source','word_vocabulary_source',
        'initial_reader_path','resume_from_checkpoint','storage_publication','training_image','gpu_budget_path','gpu_budget_hours',
        'gpu_budget_shutdown_seconds','max_runtime_seconds','workflow_deadline_seconds','workflow_reserved_hours']
    bind = lambda key:{'$input':key}
    def resource(key, pointer, **options):
        return {'$resource':{'collection':'models','input':key,'pointer':pointer,**options}}
    def node(key, kind, settings=None, advanced=None):
        value = {'id':key,'type':kind,'settings':settings or {},'position':{'x':0,'y':0}}
        if advanced is not None: value['advanced'] = advanced
        return value
    def edge(source, target, port):
        return {'source':source,'sourceHandle':'output','target':target,'targetHandle':port}
    compute = {'node_name':bind('node'), 'gpu_ids':bind('gpus')}
    def model(key, source, label):
        value = node(key,'model',{'model_id':bind(source),'model_path':resource(source,'/path'),'source_job_id':resource(source,'/job_id')})
        value['label'] = label
        return value
    advanced = resource('reader','/training_config',exclude=protected+training_keys)
    nodes = [model('reader','reader','Starting reader'), model('reference','reference','Quality reference'), node('data','dataset',{'job_id':bind('dataset')}),
        node('inputs','verify',{'node_name':bind('node'),'max_minutes':60},resource('reader','/training_config',pick=['feature_cache_paths','feature_cache_path'])),
        node('training','train',{'$merge':[resource('reader','/training_config',pick=training_keys),
            {**compute, 'method':'ctc_head','max_minutes':bind('training_minutes'),'max_steps':bind('training_steps'),
             'save_steps':bind('checkpoint_interval'),'checkpoint_selection':'post_calibration','early_stopping_patience':0}]},advanced),
        node('calibration','calibrate',{'$merge':[resource('reader','/calibration_config',pick=['selection_subsets','retention_limits','retention_subsets','blank_bias_candidates']),
            {**compute,'max_minutes':bind('calibration_minutes'),'checkpoint_mode':'all_saved','max_checkpoint_candidates':32}]}),
        node('selection','select_model',{'desired_wer_reduction_percent':bind('quality_goal')}),
        node('ordinary','evaluate',{**compute,'max_minutes':bind('ordinary_minutes'),'method':'ctc_evaluate','split':'test'}),
        node('accented','evaluate',{**compute,'max_minutes':bind('accented_minutes'),'method':'ctc_evaluate','split':'accented-test'}),
        node('save','publish',{'name':{'$context':'/experiment/output_name'},'storage_node':{'$context':'/experiment/storage_node'}})]
    edges = [edge('data','inputs','dataset'),edge('reader','training','model'),edge('inputs','training','dataset'),
        edge('training','calibration','model'),edge('inputs','calibration','dataset'),edge('reference','calibration','baseline'),
        edge('calibration','selection','candidate'),edge('reference','selection','baseline'),
        edge('selection','ordinary','model'),edge('inputs','ordinary','dataset'),edge('selection','accented','model'),
        edge('inputs','accented','dataset'),edge('ordinary','accented','after'),edge('selection','save','model'),edge('accented','save','check'),edge('ordinary','save','additional_check')]
    training = next(value for value in nodes if value['id'] == 'training')
    calibration = next(value for value in nodes if value['id'] == 'calibration')
    nodes = [value for value in nodes if value['id'] not in {'training','calibration'}]
    edges = [value for value in edges if value['source'] not in {'training','calibration'} and value['target'] not in {'training','calibration'}]
    import copy
    previous = None
    for index in range(1,trials+1):
        prefix = 'trial-' + str(index)
        ask = node(prefix+'-ask','runtime.naim-search.ask',{'node_name':bind('node'),'max_minutes':5,
            'parameters':{'space':bind('search_space'),'metric':'evaluation.hard_wer','direction':'minimize','max_trials':trials,'seed':42,
                'constraints':[{'metric':'calibration.eligible','operator':'eq','value':True}]}})
        trained = copy.deepcopy(training); trained['id'] = prefix+'-training'
        calibrated = copy.deepcopy(calibration); calibrated['id'] = prefix+'-calibration'
        record = node(prefix+'-record','runtime.naim-search.tell',{'node_name':bind('node'),'max_minutes':5,'parameters':{}})
        for item,title in [(ask,'Suggest parameters'),(trained,'Train reader'),(calibrated,'Compare calibrated checkpoints'),(record,'Record development result')]:
            item['group'] = prefix
            item['label'] = f'Trial {index} · {title}'
        nodes.extend([ask,trained,calibrated,record])
        edges.extend([edge('reader',trained['id'],'model'),edge('inputs',trained['id'],'dataset'),
            edge(trained['id'],calibrated['id'],'model'),edge('inputs',calibrated['id'],'dataset'),edge('reference',calibrated['id'],'baseline'),
            {'source':ask['id'],'sourceHandle':'parameters','target':trained['id'],'targetHandle':'parameters'},
            {'source':ask['id'],'sourceHandle':'study','target':record['id'],'targetHandle':'study'},
            edge(calibrated['id'],record['id'],'candidate')])
        if previous: edges.append({'source':previous,'sourceHandle':'study','target':ask['id'],'targetHandle':'study'})
        previous = record['id']
    nodes.extend([node('study-selection','runtime.naim-search.best',{'node_name':bind('node'),'max_minutes':5,'parameters':{}}),
        node('winner','select_result')])
    edges.extend([{'source':previous,'sourceHandle':'study','target':'study-selection','targetHandle':'study'},edge('reader','study-selection','baseline'),
        {'source':'study-selection','sourceHandle':'selection','target':'winner','targetHandle':'selection'},edge('winner','selection','candidate')])
    nodes.append(node('model-report','model_report'))
    edges.extend([edge('selection','model-report','model'),edge('ordinary','model-report','checks'),
        edge('accented','model-report','checks'),edge('save','model-report','after')])
    # Positions are editable. The browser can also arrange these by dependency.
    for index,item in enumerate(nodes): item['position'] = {'x':index*330,'y':0}
    reader = lambda title, description:field(title,description,**{'x-naim-resource':{'collection':'models','required_fields':['job_id','reader_path','training_config','calibration_config'],'match':{'calibrated':True},'match_parameter':{'node_name':'node'},'match_resource':{'dataset_id':{'collection':'datasets','input':'dataset','pointer':'/artifact/manifest_sha256'}}}})
    properties = {
        'reader':reader('Initial reader','Continue from a saved EmbeddingGemma 2 reader. Its architecture, verified cache references and sampling settings are inherited.'),
        'reference':reader('Quality reference','A calibrated reference on the same development dataset. The selection step keeps the reference if the new candidate fails its quality limits.'),
        'dataset':field('Prepared speech dataset','Choose a checked storage dataset with train, validation, test and accented-test partitions.',**{'x-naim-resource':{'collection':'datasets'}}),
        'node':field('Compute node','Use the node with the selected reader and matching verified feature caches.',format='naim:cuda-node'),
        'gpus':field('CUDA GPUs','Explicit device indices or GPU UUIDs. Only these devices are exposed to the run.','array',items={'type':'string','minLength':1},minItems=1,maxItems=1,uniqueItems=True,default=['0']),
        'training_minutes':field('Training time limit · minutes','Maximum time for each reader trial. Loading and validation count toward this limit. Calibration and final tests have separate limits.','number',minimum=1,maximum=10080,default=30),
        'training_steps':field('Maximum optimizer steps','A second training limit. Training stops when either its step or time limit is reached.','integer',minimum=1,default=1000),
        'checkpoint_interval':field('Reader snapshot interval','Save a small reader snapshot at this many optimizer steps. Native resume checkpoints remain bounded. Up to 31 reader snapshots can be compared after calibration.','integer',minimum=1,default=250),
        'calibration_minutes':field('Checkpoint comparison time limit','Calibrate every saved reader on development audio before choosing the best eligible result. Partial comparisons cannot pass.','number',minimum=1,maximum=10080,default=60),
        'ordinary_minutes':field('Full ordinary test time limit','Run the complete ordinary held-out test. No test row is used for selection.','number',minimum=1,default=10),
        'accented_minutes':field('Full accented test time limit','Run the complete independent accented test. Invalid audio retains its reference and an empty hypothesis.','number',minimum=1,default=6),
        'quality_goal':field('Desired WER reduction (%)','Compare mean development WER with the reference. A missed goal is reported. It does not hide the complete held-out test results.','number',minimum=0,maximum=100,default=20),
    }
    properties = {key:properties[key] for key in ['dataset','node','reader','reference'] + [key for key in properties if key not in {'dataset','node','reader','reference'}]}
    from executors.search_manifest import build as search_manifest
    properties['search_space'] = search_manifest('example.invalid/runtime@sha256:'+'a'*64)['operations'][0]['parameters']['properties']['space']
    return {'budget_hint_hours':round(trials * 1.5 + 16/60 + .5,2),'id':'embeddinggemma2_reader_' + str(trials),'label':'EmbeddingGemma 2 · ' + str(trials) + ' bounded trial' + ('s' if trials != 1 else ''),
        'description':'Continue a frozen-encoder speech reader, compare saved checkpoints after calibration, run both full held-out tests and save the checked package.',
        'parameters':{'type':'object','x-naim-order':['dataset','node','reader','reference','gpus','search_space','training_minutes','training_steps','checkpoint_interval','calibration_minutes','ordinary_minutes','accented_minutes','quality_goal'],'properties':properties,'required':['reader','reference','dataset','node','gpus'],'additionalProperties':False},
        'graph':{'nodes':nodes,'edges':edges,'auto_layout':True}}
